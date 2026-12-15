#ifndef CEPHEUS_UFS_NPA_AVAILABLE_H
#define CEPHEUS_UFS_NPA_AVAILABLE_H

/* EFINpa.h 0x10002, QueryResourceAvailable, boot_images/QcomPkg on SDM670.
 * Only the public prefix through that method is represented here. */
struct ufs_npa_protocol {
	uint64_t revision;
	void (EFIAPI *previous[13])(void);
	efi_status (EFIAPI *available)(const char *, uint32_t *);
};
_Static_assert(offsetof(struct ufs_npa_protocol, available) == 112, "NPA availability ABI");

static void
ufs_npa_available(void)
{
	static const efi_guid guid = { 0x79d6c870, 0x725e, 0x489e,
	    { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 } };
	static const char *const names[] = { "/clk/ipa", "/arc/client/rail_cx",
	    "/arc/client/rail_mx", "/vcs/vdd_gx" };
	const char *stage;
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || running_live || cores_left_on) {
		fb_reply("FAIL", "requires quiescent cepheus");
		return;
	}
	if (str_eq(last_result, "idle") && !npa_ufs_reads) {
		stage = "idle";
	} else if (starts_with(last_result, "returned ") && npa_ufs_reads) {
		stage = "returned";
	} else {
		fb_reply("FAIL", "requires idle or returned after successful XNU UFS reads");
		return;
	}
	const struct ufs_npa_protocol *npa = NULL;
	efi_status rc = BS->locate_protocol(&guid, NULL, (void **)&npa);
	if (rc || !npa || npa->revision != 0x10002 || !npa->available) {
		fb_reply("FAIL", "NPA availability ABI 0x10002 unavailable");
		return;
	}
	char codes[4][2] = { {0} };
	for (unsigned i = 0; i < 4; i++) {
		uint32_t status = UINT32_MAX;
		rc = npa->available(names[i], &status);
		codes[i][0] = rc ? 'E' : status == 0 ? '+' : status == 2 ? '-' : '?';
		print("npa-ufs: %s reads=%d %s efi=%x npa=%x\n", stage, npa_ufs_reads,
		    names[i], rc, (uint64_t)status);
	}
	char result[60];
	format_into(result, sizeof(result), "%s reads=%d ipa=%s cx=%s mx=%s gx=%s", stage,
	    npa_ufs_reads, codes[0], codes[1], codes[2], codes[3]);
	fb_reply("OKAY", result);
}
#endif
