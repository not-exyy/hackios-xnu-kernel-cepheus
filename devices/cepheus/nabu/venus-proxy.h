/* Short ACTIVE-only video transaction in early camera boot. No sleeping DRV,
 * other streaming client, CPU/GPU level change or system suspend in this scope.
 * Update ONLY unclaimed MM2, MM3. Never synthesize a whole APPS vote set.
 * Active peers must cover the measured configuration and DDR path. */
#ifndef CEPHEUS_VENUS_PROXY_H
#define CEPHEUS_VENUS_PROXY_H
#define VENUS_MM_REQUEST ((1u << 29) | (1u << 14) | 182u)
/* SM8150 v2 VIDC startup (AB 6533 MB/s + 1 MB/s ARM9 on MM2/MM3),
 * PIL peak IB remains until PAS shutdown. No shared DDR voter is written. */
#define VENUS_STREAM_REQUEST ((1u << 29) | ((6534000u / 1670u) << 14) | 182u)
#define VENUS_COMMIT (1u << 30)

struct venus_proxy {
	unsigned held;
	uint32_t request;
	bool uncertain;
};
static struct venus_proxy venus_path;

static bool
venus_bus_match(const struct venus_active *a)
{
	/* Fixed v2 profile. Fail closed if any resource moved or changed
	 * scale. No assumption about a corresponding sleep-set value. */
	static const uint32_t units[] = {3910000,3910000,530000,530000,20000,
	    1670000,1670000,3910000,2050000,1};
	static const uint8_t widths[] = {32,8,8,8,4,32,32,64,16,0};
	static const uint8_t vcd[] = {1,1,3,3,5,4,4,1,0,11};
	for (unsigned i = 3; i < VENUS_NRES; i++) {
		unsigned s, length = 0;
		const struct cmd_db_entry *e = venus_power_find(cmd_db,cmd_db_bytes,venus_bus_name[i],CMD_DB_BCM,&s);
		if (!e || e->address != venus_bus_addr[i]) return false;
		const uint8_t *aux = darwin_cmd_db_data(cmd_db,cmd_db_bytes,s,e,&length);
		if (!aux || length < 7) return false;
		uint32_t unit = aux[0] | ((uint32_t)aux[1] << 8) | ((uint32_t)aux[2] << 16) | ((uint32_t)aux[3] << 24);
		if (unit != units[i-3] || aux[4] != widths[i-3] || aux[5] || aux[6] != vcd[i-3]) return false;
	}
	/* SH0 and MC0 IB cover 304 MB/s PIL, and 3936 MB/s for the brief
	 * authentication job, including the 4x BCM/link width ratio. */
	return !a->raw[8] && !a->raw[9] && a->raw[12] == 0x20000008 &&
	    a->raw[10] >> 28 == 2 && a->raw[11] >> 28 == 2 &&
	    ((a->raw[10] >> 14) & 0x3fff) >= 100 && ((a->raw[11] >> 14) & 0x3fff) >= 192 &&
	    (a->raw[10] & 0x3fff) >= 4027 && (a->raw[11] & 0x3fff) >= 7680;
}

static bool
venus_mm_one(unsigned i, uint32_t old, uint32_t now)
{
	uint32_t value = ~0u;
	if (rpmh_transfer_locked(1,&venus_bus_addr[i],NULL,&value) != RPMH_DONE || value != old) return false;
	uint32_t cmd = now | VENUS_COMMIT;
	enum rpmh_sent rc = rpmh_transfer_locked(1,&venus_bus_addr[i],&cmd,NULL);
	if (rc == RPMH_NOT_SENT) return false;
	if (rc != RPMH_DONE || rpmh_transfer_locked(1,&venus_bus_addr[i],NULL,&value) != RPMH_DONE ||
	    value != now) {
		say("venus-mm: index=%u rc=%d want=%#x read=%#x\n", i, (int)rc, now, value);
		venus_path.uncertain = true;
		return false;
	}
	return true;
}

static bool
venus_mm(bool acquire, const struct venus_active *a, bool stream)
{
	bool ok = !venus_path.uncertain;
	uint32_t v;
	if (acquire && (!venus_bus_match(a) || venus_path.held || leaving)) {
		say("venus-mm: bus preconditions failed\n");
		return false;
	}
	if (acquire && stream && (((a->raw[10] >> 14) & 0x3fff) < 1772 ||
	    ((a->raw[11] >> 14) & 0x3fff) < 3380)) return false;
	darwin_rpmh_lock();
	if (acquire) {
		venus_path.request = stream ? VENUS_STREAM_REQUEST : VENUS_MM_REQUEST;
		for (unsigned i = 0; ok && i < VENUS_NRES; i++)
			ok = rpmh_transfer_locked(1,&venus_bus_addr[i],NULL,&v) == RPMH_DONE && v == a->raw[i];
		/* Separate, complete one-command groups, from the sink upstream. */
		while (ok && venus_path.held < 2) {
			ok = venus_mm_one(9 - venus_path.held, 0, venus_path.request);
			if (ok) venus_path.held++;
		}
	} else {
		while (ok && venus_path.held) {
			ok = venus_mm_one(10 - venus_path.held, venus_path.request, 0);
			if (ok) venus_path.held--;
		}
	}
	darwin_rpmh_unlock();
	say("venus-mm: acquire=%u ok=%u held=%u uncertain=%u\n", (unsigned)acquire,
	    (unsigned)ok, venus_path.held, (unsigned)venus_path.uncertain);
	return ok;
}
#endif
