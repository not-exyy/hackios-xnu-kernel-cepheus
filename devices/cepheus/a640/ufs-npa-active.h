#ifndef CEPHEUS_UFS_NPA_ACTIVE_H
#define CEPHEUS_UFS_NPA_ACTIVE_H

enum npa_sample_state { NPA_PENDING, NPA_SAMPLED, NPA_IRQ_MASKED, NPA_LOOKUP_FAILED, NPA_MISSED_FIRST };
struct npa_active_sample {
	uint64_t reads;
	enum npa_sample_state state;
	efi_status efi[4];
	uint32_t npa[4];
};
static struct npa_active_sample npa_samples[2];
static unsigned npa_next_sample;
static const unsigned npa_thresholds[] = { 1, 256 };
static const struct ufs_npa_protocol *npa_active_iface;
static efi_status npa_active_locate_status;

static void
npa_active_reset(void)
{
	memset(npa_samples, 0, sizeof(npa_samples));
	npa_next_sample = 0;
	npa_active_iface = NULL;
	npa_active_locate_status = 0;
}

/* Called prior to starting XNU, after block_start. No NPA methods run here.
 * Only cache an EFI interface matching the ABI confirmed on this platform. */
static void
npa_active_prepare(void)
{
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || !block_enabled) {
		return;
	}
	const struct ufs_npa_protocol *p = NULL;
	npa_active_locate_status = BS->locate_protocol(&ufs_npa_guid, NULL, (void **)&p);
	if (!npa_active_locate_status && p && p->revision == 0x10002 && p->available) {
		npa_active_iface = p;
	}
}

/* Called by the boot CPU's outer watch loop immediately after block_poll.
 * usb_wait can service reads too; report a skipped first boundary explicitly.
 * No EFI calls occur during ordinary polls or after IRQ masking. */
static void
npa_active_poll(int watching_only)
{
	while (npa_next_sample < 2 && npa_ufs_reads >= npa_thresholds[npa_next_sample]) {
		unsigned index = npa_next_sample++;
		struct npa_active_sample *sample = &npa_samples[index];
		sample->reads = npa_ufs_reads;
		if (index == 0 && npa_ufs_reads != 1) {
			sample->state = NPA_MISSED_FIRST;
		} else if (watching_only) {
			sample->state = NPA_IRQ_MASKED;
		} else if (!npa_active_iface) {
			sample->state = NPA_LOOKUP_FAILED;
		} else {
			for (unsigned i = 0; i < 4; i++) {
				sample->npa[i] = UINT32_MAX;
				sample->efi[i] = npa_active_iface->available(ufs_npa_names[i], &sample->npa[i]);
			}
			sample->state = NPA_SAMPLED;
		}
	}
}

static const char *
npa_active_state(enum npa_sample_state state)
{
	switch (state) {
	case NPA_SAMPLED: return "sampled";
	case NPA_IRQ_MASKED: return "IRQs masked";
	case NPA_LOOKUP_FAILED: return "NPA ABI unavailable";
	case NPA_MISSED_FIRST: return "first read missed in USB service";
	default: return "threshold unreached";
	}
}

static void
npa_active_log(void)
{
	for (unsigned index = 0; index < 2; index++) {
		const struct npa_active_sample *sample = &npa_samples[index];
		print("npa-active: threshold=%d reads=%d state=%s locate=%x\n",
		    (uint64_t)npa_thresholds[index], sample->reads, npa_active_state(sample->state), npa_active_locate_status);
		if (sample->state == NPA_SAMPLED) {
			for (unsigned i = 0; i < 4; i++) {
				print("npa-active: threshold=%d %s efi=%x npa=%x\n",
				    (uint64_t)npa_thresholds[index], ufs_npa_names[i], sample->efi[i], (uint64_t)sample->npa[i]);
			}
		}
	}
}

/* Getvar only formats the saved result. Repeated retrieval never calls NPA. */
static void
npa_active_reply(unsigned index)
{
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || running_live || cores_left_on ||
	    !starts_with(last_result, "returned ")) {
		fb_reply("FAIL", "requires returned XNU on quiescent cepheus");
		return;
	}
	const struct npa_active_sample *sample = &npa_samples[index];
	char reply[60];
	if (sample->state != NPA_SAMPLED) {
		format_into(reply, sizeof(reply), "%s reads=%d", npa_active_state(sample->state), sample->reads);
		fb_reply("FAIL", reply);
		return;
	}
	char codes[4][2] = { { 0 } };
	for (unsigned i = 0; i < 4; i++) {
		codes[i][0] = sample->efi[i] ? 'E' : sample->npa[i] == 0 ? '+' : sample->npa[i] == 2 ? '-' : '?';
	}
	format_into(reply, sizeof(reply), "active@%d reads=%d ipa=%s cx=%s mx=%s gx=%s",
	    (uint64_t)npa_thresholds[index], sample->reads, codes[0], codes[1], codes[2], codes[3]);
	fb_reply("OKAY", reply);
}
#endif
