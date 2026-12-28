/* PAS's temporary crypto bandwidth on the cepheus APPS DRV2.
 * Caller owns the VIDC transaction, RX2 lease and shared SH0/MC0/ACV
 * floors. Only the three checked path entries below may be changed here.
 * No sleep/wake changes. Call release even on a failed hold. */
#ifndef CEPHEUS_VENUS_CRYPTO_H
#define CEPHEUS_VENUS_CRYPTO_H

static const char *const venus_crypto_name[3] = { "CE0", "SN11", "SN0" };
static struct {
	uint32_t want[3], original[3], applied[3];
	uint64_t lease;
	unsigned owned;
	bool measured, held;
} venus_crypto;

static bool
venus_crypto_refuse(const char *reason)
{
	say("venus-crypto: refused=%s\n", reason);
	return false;
}

/* Return a mask of unique, address-checked entries safe for ACTIVE reads.
 * A missing, malformed or unrepresentable rate leaves want[i] zero and
 * prevents the whole vote. A partial survey still reports its good peers. */
static unsigned
venus_crypto_metadata(uint32_t addr[3], uint32_t want[3], bool report)
{
	if (!cmd_db || cmd_db_bytes < sizeof(*cmd_db) || (uintptr_t)cmd_db % __alignof__(*cmd_db) ||
	    !darwin_cmd_db_valid(cmd_db)) {
		say("venus-crypto: refused=cmd_db bytes=%u\n", cmd_db_bytes);
		return 0;
	}
	for (unsigned s = 0; s < CMD_DB_SLAVES; s++) {
		const struct cmd_db_slave *slave = &cmd_db->slave[s];
		if (slave->id == CMD_DB_BCM && (slave->count > CMD_DB_MOST_ENTRIES ||
		    slave->header_offset % __alignof__(struct cmd_db_entry) ||
		    slave->header_offset + slave->count * sizeof(struct cmd_db_entry) > cmd_db_bytes - sizeof(*cmd_db))) {
			say("venus-crypto: refused=bcm_table slave=%u count=%u\n", s, (unsigned)slave->count);
			return 0;
		}
	}
	unsigned found = 0;
	for (unsigned i = 0; i < 3; i++) {
		unsigned s = 0, len = 0;
		const char *name = venus_crypto_name[i];
		const struct cmd_db_entry *e = venus_power_find(cmd_db, cmd_db_bytes, name, CMD_DB_BCM, &s);
		if (!e) {
			say("venus-crypto: bcm=%s refused=missing_or_duplicate\n", name);
			continue;
		}
		if ((e->address >> 16) != CMD_DB_BCM || (e->address & 3)) {
			say("venus-crypto: bcm=%s refused=address addr=%#x\n", name, e->address);
			continue;
		}
		bool alias = false;
		for (unsigned j = 0; j < VENUS_NRES; j++)
			if (e->address == venus_bus_addr[j]) alias = true;
		for (unsigned j = 0; j < CMD_DB_SLAVES; j++) {
			if (cmd_db->slave[j].id != CMD_DB_BCM) continue;
			for (unsigned k = 0; k < cmd_db->slave[j].count; k++) {
				const struct cmd_db_entry *other = darwin_cmd_db_entry(cmd_db, cmd_db_bytes, j, k);
				if (!other || (other != e && other->address == e->address)) alias = true;
			}
		}
		if (alias) {
			say("venus-crypto: bcm=%s refused=alias addr=%#x\n", name, e->address);
			continue;
		}
		addr[i] = e->address;
		found |= 1u << i;
		const uint8_t *aux = darwin_cmd_db_data(cmd_db, cmd_db_bytes, s, e, &len);
		if (!aux || len < 7) {
			say("venus-crypto: bcm=%s addr=%#x refused=aux len=%u\n", name, addr[i], len);
			continue;
		}
		uint32_t unit = aux[0] | (uint32_t)aux[1] << 8 | (uint32_t)aux[2] << 16 | (uint32_t)aux[3] << 24;
		unsigned width = aux[4] | (unsigned)aux[5] << 8, vcd = aux[6];
		if (!unit || !width || vcd >= 16) {
			say("venus-crypto: bcm=%s addr=%#x unit=%u width=%u vcd=%u refused=scale\n",
			    name, addr[i], unit, width, vcd);
			continue;
		}
		/* MiCode scm_pas_bw_tbl, single-port nodes 125, 10064, 10073. */
		unsigned port = i ? 16 : 8;
		uint64_t x = 393600000ull * width / port / unit;
		uint64_t y = 3936000000ull * width / port / unit;
		/* power2 on cepheus. Never saturate a rate computed with a
		 * different resource's units. MiCode tcs_cmd_gen() clamps both
		 * axes individually. At CE0 the raw rates are 57865 and 578653. */
		static const uint32_t expected[] = {0x500a0, 0x5006c, 0x50078};
		if (addr[i] != expected[i] || unit != (i ? 530000u : 6802u) ||
		    width != port || vcd != (i ? 3u : 6u)) {
			say("venus-crypto: bcm=%s addr=%#x unit=%u width=%u vcd=%u refused=profile\n",
			    name, addr[i], unit, width, vcd);
			continue;
		}
		if (x > 0x3fff) x = 0x3fff;
		if (y > 0x3fff) y = 0x3fff;
		want[i] = (1u << 29) | ((uint32_t)(x ? x : 1) << 14) | (uint32_t)(y ? y : 1);
		if (report) say("venus-crypto: bcm=%s addr=%#x unit=%u width=%u vcd=%u want=%#x\n",
		    name, addr[i], unit, width, vcd, want[i]);
	}
	return found;
}

static bool
venus_crypto_get(unsigned i, uint32_t *value)
{
	return rpmh_transfer_locked(1, &venus_crypto_addr[i], NULL, value) == RPMH_DONE;
}

static bool
venus_crypto_read(void)
{
	uint64_t lease = 0;
	uint32_t addr[3] = {0}, want[3] = {0}, raw[3] = {0}, repeat[3] = {0};
	if (venus_crypto.owned || venus_crypto.held) return venus_crypto_refuse("already_held");
	venus_crypto.measured = false;
	if (leaving || !sm8150() || !rsc || RSC_PHYS != 0x18220000 || RSC_TCS_BASE != 0xd00)
		return venus_crypto_refuse("rsc_or_exit");
	if (!PE_parse_boot_argn("gpu_lease_pa", &lease, sizeof(lease)))
		return venus_crypto_refuse("lease_arg");
	if (!camera_rx2_held(lease)) return venus_crypto_refuse("lease_before");
	unsigned valid = venus_crypto_metadata(addr, want, true);
	if (!valid) return venus_crypto_refuse("no_address");
	unsigned samples[3] = {0}, stable = 0;
	darwin_rpmh_lock();
	memcpy(venus_crypto_addr, addr, sizeof(addr));
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < 3; i++) {
			if (!(valid & (1u << i))) continue;
			if (leaving || !venus_crypto_get(i, pass ? &repeat[i] : &raw[i])) goto finish;
			samples[i]++;
			if (pass && raw[i] == repeat[i]) stable |= 1u << i;
		}
	}
finish:
	darwin_rpmh_unlock();
	for (unsigned i = 0; i < 3; i++)
		say("venus-crypto: name=%s active=%#x repeat=%#x samples=%u stable=%u\n",
		    venus_crypto_name[i], raw[i], repeat[i], samples[i], (stable >> i) & 1);
	if (valid != 7 || !want[0] || !want[1] || !want[2]) return venus_crypto_refuse("metadata");
	if (stable != 7) return venus_crypto_refuse("read_or_unstable");
	if (!camera_rx2_held(lease)) return venus_crypto_refuse("lease_after");
	memcpy(venus_crypto.original, raw, sizeof(raw));
	memcpy(venus_crypto.want, want, sizeof(want));
	venus_crypto.lease = lease;
	venus_crypto.measured = true;
	return true;
}

/* Source to sink on release. If a peer changed a word we can no longer
 * attribute it to this transaction. Retain all remaining dependencies. */
static bool
venus_crypto_undo_locked(void)
{
	for (unsigned i = 0; i < 3; i++) {
		if (!(venus_crypto.owned & (1u << i))) continue;
		uint32_t raw, restore = venus_crypto.original[i] | (1u << 30);
		if (!venus_crypto_get(i, &raw)) return false;
		if (raw != venus_crypto.original[i]) {
			if (raw != venus_crypto.applied[i] ||
			    rpmh_transfer_locked(1, &venus_crypto_addr[i], &restore, NULL) != RPMH_DONE ||
			    !venus_crypto_get(i, &raw) || raw != venus_crypto.original[i]) return false;
		}
		venus_crypto.owned &= ~(1u << i);
	}
	venus_crypto.held = false;
	return true;
}

static bool
venus_crypto_release(void)
{
	if (!venus_crypto.owned && !venus_crypto.held) return true;
	darwin_rpmh_lock();
	bool ok = venus_crypto_undo_locked();
	darwin_rpmh_unlock();
	say("venus-crypto: released=%u retained=%#x\n", (unsigned)ok, venus_crypto.owned);
	return ok;
}

static bool
venus_crypto_hold(void)
{
	uint32_t addr[3] = {0}, want[3] = {0};
	if (!venus_crypto.measured || venus_crypto.held || venus_crypto.owned || leaving ||
	    !camera_rx2_held(venus_crypto.lease) || venus_crypto_metadata(addr, want, false) != 7 ||
	    memcmp(addr, venus_crypto_addr, sizeof(addr)) || memcmp(want, venus_crypto.want, sizeof(want)))
		return venus_crypto_refuse("hold_preflight");
	bool ok = false;
	darwin_rpmh_lock();
	/* Sole writer in the early boot probe. Recheck every baseline before
	 * modifying any. Never lower a vote or replace an unknown aggregate. */
	for (unsigned i = 0; i < 3; i++) {
		uint32_t raw;
		if (leaving || !venus_crypto_get(i, &raw) || raw != venus_crypto.original[i]) goto out;
		venus_crypto.applied[i] = want[i];
		if (!raw) continue;
		if (i == 2 && raw == 0x213c44f1 && !venus_crypto.original[0] && !venus_crypto.original[1]) {
			/* SN0 X is the rounded aggregate, Y a peak. MiCode adds AB
			 * before division. Ceil only the extra contribution so the
			 * unknown fractional baseline costs at most one extra unit.
			 * Y takes the larger of the two independently rounded peaks. */
			uint32_t x = ((raw >> 14) & 0x3fff) + (393600000u + 529999u) / 530000u;
			uint32_t y = want[i] & 0x3fff;
			if (x > 0x3fff || y < (raw & 0x3fff)) goto out;
			venus_crypto.applied[i] = (1u << 29) | (x << 14) | y;
			continue;
		}
		if ((raw >> 28) != 2 || ((raw >> 14) & 0x3fff) < ((want[i] >> 14) & 0x3fff) ||
		    (raw & 0x3fff) < (want[i] & 0x3fff)) goto out;
		venus_crypto.applied[i] = raw;
	}
	for (unsigned i = 3; i-- > 0;) {
		if (venus_crypto.original[i] == venus_crypto.applied[i]) continue;
		uint32_t value = venus_crypto.applied[i] | (1u << 30), raw;
		if (leaving || !venus_crypto_get(i, &raw) || raw != venus_crypto.original[i]) goto out;
		enum rpmh_sent sent = rpmh_transfer_locked(1, &venus_crypto_addr[i], &value, NULL);
		if (sent != RPMH_NOT_SENT) venus_crypto.owned |= 1u << i;
		if (sent != RPMH_DONE || !venus_crypto_get(i, &raw) || raw != venus_crypto.applied[i]) goto out;
	}
	venus_crypto.held = ok = true;
out:
	if (!ok) (void)venus_crypto_undo_locked();
	darwin_rpmh_unlock();
	if (ok && !camera_rx2_held(venus_crypto.lease)) {
		(void)venus_crypto_release();
		ok = false;
	}
	say("venus-crypto: held=%u owned=%#x sn0=%#x target=%#x\n", (unsigned)ok, venus_crypto.owned,
	    venus_crypto.original[2], venus_crypto.applied[2]);
	return ok;
}
#endif
