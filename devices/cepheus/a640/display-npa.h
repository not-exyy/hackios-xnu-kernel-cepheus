#ifndef CEPHEUS_DISPLAY_NPA_H
#define CEPHEUS_DISPLAY_NPA_H

/* Qualcomm EFINpa.h revision 0x10002, AArch64. Only the two public query
 * methods have signatures. No request, client or direct PMIC interface. */
struct display_npa_result {
	uint32_t type;
	union { uint32_t state; uint64_t value64; } data;
};
struct display_npa_protocol {
	uint64_t revision;
	void (EFIAPI *before_available[13])(void);
	efi_status (EFIAPI *available)(const char *, uint32_t *);
	void (EFIAPI *before_by_name[7])(void);
	efi_status (EFIAPI *by_name)(const char *, uint32_t, struct display_npa_result *, uint32_t *);
};
_Static_assert(offsetof(struct display_npa_protocol, available) == 112, "NPA availability slot");
_Static_assert(offsetof(struct display_npa_protocol, by_name) == 176, "NPA query-by-name slot");
_Static_assert(offsetof(struct display_npa_result, data) == 8 && sizeof(struct display_npa_result) == 16,
    "AArch64 NPA query result");

static void
display_npa_read(const struct display_npa_protocol *npa, const char *name, char out[12])
{
	uint32_t status = UINT32_MAX;
	efi_status rc = npa->available(name, &status);
	if (rc || status) {
		if (rc) {
			format_into(out, 12, "avail-efi");
		} else if (status == 2) {
			format_into(out, 12, "absent");
		} else {
			format_into(out, 12, "A%x", (uint64_t)status);
		}
		return;
	}
	struct display_npa_result result = { .type = UINT32_MAX };
	status = UINT32_MAX;
	/* NPA_QUERY_CURRENT_STATE = 0. Only NPA_QUERY_TYPE_STATE = 0 is scalar state. */
	rc = npa->by_name(name, 0, &result, &status);
	if (rc) {
		format_into(out, 12, "query-efi");
	} else if (status) {
		format_into(out, 12, "Q%x", (uint64_t)status);
	} else if (result.type) {
		format_into(out, 12, "T%x", (uint64_t)result.type);
	} else {
		format_into(out, 12, "0x%x", (uint64_t)result.data.state);
	}
}

static void
display_npa(int arc)
{
	static const efi_guid guid = { 0x79d6c870, 0x725e, 0x489e,
	    { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 } };
	const char *phase;
	if (!PLAT || !str_eq(PLAT->name, "cepheus") || running_live || cores_left_on) {
		fb_reply("FAIL", "requires quiescent cepheus");
		return;
	}
	if (str_eq(last_result, "idle") && !npa_ufs_reads) {
		phase = "i";
	} else if (starts_with(last_result, "returned ") && npa_ufs_reads) {
		phase = "r";
	} else {
		fb_reply("FAIL", "requires idle or returned after successful XNU UFS reads");
		return;
	}
	const struct display_npa_protocol *npa = NULL;
	efi_status rc = BS->locate_protocol(&guid, NULL, (void **)&npa);
	if (rc || !npa || npa->revision != 0x10002 || !npa->available || !npa->by_name) {
		fb_reply("FAIL", "NPA query ABI 0x10002 unavailable");
		return;
	}
	static const char *const display[] = { "/pmic/client/disp_prim",
	    "/pmic/client/disp_prim_amoled", "/pmic/client/disp_prim_amoled_f11" };
	static const char *const rails[] = { "/arc/client/rail_mmcx",
	    "/arc/client/rail_cx", "/arc/client/rail_mx" };
	const char *const *names = arc ? rails : display;
	char values[3][12], msg[61];
	for (unsigned i = 0; i < 3; i++) {
		display_npa_read(npa, names[i], values[i]);
	}
	format_into(msg, sizeof(msg), arc ? "%s/%x m=%s c=%s x=%s" : "%s/%x p=%s a=%s f=%s",
	    phase, npa_ufs_reads, values[0], values[1], values[2]);
	fb_reply("OKAY", msg);
}
#endif
