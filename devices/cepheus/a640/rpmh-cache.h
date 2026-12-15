/* EFI_RPMH_PROTOCOL, Qualcomm EFIRpmh.h revision 0x10001.
 * Inspect the public lookup result without dereferencing its opaque pointer.
 * Addresses are from the SM8150 command database captured on this handset.
 */
struct cx_rpmh_protocol {
	uint64_t revision;
	void (EFIAPI *unused[9])(void);
	efi_status (EFIAPI *find)(uint32_t, void **);
};
_Static_assert(offsetof(struct cx_rpmh_protocol, find) == 80, "RPMh lookup ABI");

static void
cx_cache_query(void)
{
	static const efi_guid guid = { 0xe1d0b573, 0xf29f, 0x495d,
	    { 0x93, 0x52, 0xca, 0x0d, 0xd4, 0x2a, 0x0a, 0x74 } };
	const struct cx_rpmh_protocol *rpmh = NULL;
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || running_live || cores_left_on) {
		fb_reply("FAIL", "requires quiescent cepheus");
		return;
	}
	efi_status s = BS->locate_protocol(&guid, NULL, (void **)&rpmh);
	char result[60];
	if (s || !rpmh || rpmh->revision != 0x10001 || !rpmh->find) {
		format_into(result, sizeof(result), "loc=%x rev=%x", s, rpmh ? rpmh->revision : 0);
		fb_reply("FAIL", result);
		return;
	}
	static const uint32_t address[] = { 0x30000, 0x30010, 0x30050 };
	static const char *const names[] = { "cx", "mx", "gfx" };
	char flags[4] = {0};
	for (unsigned i = 0; i < 3; i++) {
		void *entry = NULL;
		s = rpmh->find(address[i], &entry);
		flags[i] = s ? 'E' : entry ? '+' : '-';
		print("rpmh-cache: %s address=%x efi=%x present=%d\n", names[i],
		    (uint64_t)address[i], s, (uint64_t)(s == 0 && entry != NULL));
	}
	format_into(result, sizeof(result), "rev=10001 cx/mx/gfx=%s", flags);
	fb_reply("OKAY", result);
}
