/* Host fixture for the isolated EFI command. The four audited requests are the
 * only NPA operations provided. No physical device or firmware is needed. */
#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "efi.h"

static const struct test_platform { const char *name; } cepheus = { "cepheus" }, other = { "other" };
static const struct test_platform *PLAT = &cepheus;
static efi_boot_services services, *BS = &services;
static int running_live, cores_left_on, logs, locates;
static uint64_t npa_ufs_reads;
static const char *last_result = "idle", *reply_code;
static char reply[64];
static unsigned calls;
static efi_status locate_error;
static int str_eq(const char *a, const char *b) { return !strcmp(a, b); }
static int starts_with(const char *a, const char *b) { return !strncmp(a, b, strlen(b)); }
static void fb_reply(const char *code, const char *text)
{
	reply_code = code;
	assert(strlen(text) < 60);
	snprintf(reply, sizeof(reply), "%s", text);
}
static void print(const char *fmt, ...)
{
	(void)fmt;
	logs++;
}
static void format_into(char *out, uint32_t len, const char *fmt, ...)
{
	(void)fmt;
	va_list ap;
	va_start(ap, fmt);
	const char *stage = va_arg(ap, const char *);
	uint64_t count = va_arg(ap, uint64_t);
	const char *flags[4];
	for (unsigned i = 0; i < 4; ++i) flags[i] = va_arg(ap, char *);
	va_end(ap);
	snprintf(out, len, "%s reads=%" PRIu64 " ipa=%s cx=%s mx=%s gx=%s",
	    stage, count, flags[0], flags[1], flags[2], flags[3]);
}
#include "ufs-npa-available.h"
static struct ufs_npa_protocol protocol;
static int no_protocol;
static efi_status locate(const efi_guid *guid, void *registration, void **p)
{
	const efi_guid expected = { 0x79d6c870, 0x725e, 0x489e, { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 } };
	assert(!registration && !memcmp(guid, &expected, sizeof(*guid)));
	locates++;
	*p = no_protocol ? NULL : &protocol;
	return locate_error;
}
static efi_status available(const char *name, uint32_t *s)
{
	static const char *names[] = { "/clk/ipa", "/arc/client/rail_cx", "/arc/client/rail_mx", "/vcs/vdd_gx" };
	unsigned i = calls++ % 4;
	assert(!strcmp(name, names[i]) && *s == UINT32_MAX);
	*s = i == 1 ? 2u : i == 3 ? 9u : 0u;
	return i == 2 ? EFI_ERROR_BIT | 7u : 0;
}
static void reject_without_query(void)
{
	unsigned before = calls; int located_before = locates;
	ufs_npa_available();
	assert(!strcmp(reply_code, "FAIL") && before == calls && located_before == locates);
}
int main(void)
{
	services.locate_protocol = locate;
	protocol.revision = 0x10002;
	protocol.available = available;
	ufs_npa_available();
	assert(!strcmp(reply, "idle reads=0 ipa=+ cx=- mx=E gx=?") && !strcmp(reply_code, "OKAY"));
	running_live = 1; reject_without_query(); running_live = 0;
	last_result = "returned 326 0"; reject_without_query();
	npa_ufs_reads = 27; cores_left_on = 1; reject_without_query(); cores_left_on = 0;
	last_result = "running 0 0"; reject_without_query();
	last_result = "early-exception 0 10"; reject_without_query();
	last_result = "idle"; reject_without_query();
	last_result = "returned 0 0"; PLAT = &other; reject_without_query(); PLAT = &cepheus;
	ufs_npa_available();
	assert(!strcmp(reply, "returned reads=27 ipa=+ cx=- mx=E gx=?") && calls == 8 && logs == 8);
	protocol.revision++; ufs_npa_available(); assert(!strcmp(reply_code, "FAIL"));
	protocol.revision--; locate_error = EFI_ERROR_BIT; ufs_npa_available(); assert(!strcmp(reply_code, "FAIL"));
	locate_error = 0; no_protocol = 1; ufs_npa_available(); assert(!strcmp(reply_code, "FAIL"));
	no_protocol = 0; protocol.available = NULL; ufs_npa_available();
	assert(!strcmp(reply_code, "FAIL") && calls == 8 && logs == 8);
	puts("PASS model: idle/returned with simulated successful UFS read count, running/stale/foreign/ABI refusal, four allowed lookups, distinct statuses");
}
