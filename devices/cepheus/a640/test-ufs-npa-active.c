/* Compile against the two headers in an active RX2 build directory. */
#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <efi.h>

static const struct test_platform { const char *name; } cepheus = { "cepheus" };
static const struct test_platform *PLAT = &cepheus;
static int running_live, cores_left_on, block_enabled = 1;
static const char *last_result = "idle";
static uint64_t npa_ufs_reads;
static efi_boot_services services, *BS = &services;
static unsigned locates, queries, logs;
static char reply[64];
static const char *code;
static int str_eq(const char *a, const char *b) { return !strcmp(a,b); }
static int starts_with(const char *a, const char *b) { return !strncmp(a,b,strlen(b)); }
static void fb_reply(const char *status, const char *msg)
{
	code = status;
	assert(strlen(msg)<60);
	strcpy(reply,msg);
}
static void print(const char *fmt, ...) { (void)fmt; logs++; }

/* Host equivalent of the loader's %d (uint64_t) and %s. */
static void format_into(char *s, uint32_t n, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	size_t pos=0;
	while (*fmt) {
		if (*fmt != '%') { assert(pos+1<n); s[pos++]=*fmt++; continue; }
		fmt++;
		char kind=*fmt++;
		int added;
		if (kind=='d') added=snprintf(s+pos,n-pos,"%" PRIu64,va_arg(ap,uint64_t));
		else { assert(kind=='s'); added=snprintf(s+pos,n-pos,"%s",va_arg(ap,const char *)); }
		assert(added>=0 && pos+(size_t)added<n);
		pos+=(size_t)added;
	}
	s[pos]=0;
	va_end(ap);
}
#include <ufs-npa-available.h>
#include <ufs-npa-active.h>

static struct ufs_npa_protocol protocol;
static efi_status locate(const efi_guid *guid, void *registration, void **iface)
{
	assert(!registration && !memcmp(guid,&ufs_npa_guid,sizeof(*guid)));
	locates++;
	*iface=&protocol;
	return 0;
}
static efi_status available(const char *name, uint32_t *value)
{
	static const char *const expected[]={"/clk/ipa","/arc/client/rail_cx","/arc/client/rail_mx","/vcs/vdd_gx"};
	unsigned i=queries++%4;
	assert(!strcmp(name,expected[i]) && *value==UINT32_MAX);
	*value=i==1 ? 2u : i==2 ? 9u : 0u;
	return i==3 ? EFI_ERROR_BIT | 7u : 0;
}
static void begin(void)
{
	npa_ufs_reads=0;
	npa_active_reset();
	npa_active_prepare();
}
int main(void)
{
	services.locate_protocol=locate;
	protocol.revision=0x10002;
	protocol.available=available;
	ufs_npa_available();
	assert(queries==4 && locates==1);
	queries=locates=logs=0;
	begin();
	assert(locates==1 && queries==0);
	running_live=1;
	for (unsigned i=0;i<1000;i++) npa_active_poll(0);
	assert(!queries);
	npa_ufs_reads=1; npa_active_poll(0);
	assert(queries==4 && npa_samples[0].reads==1);
	for (npa_ufs_reads=2;npa_ufs_reads<256;npa_ufs_reads++) npa_active_poll(0);
	assert(queries==4 && !logs);
	npa_active_poll(0);
	assert(queries==8 && npa_samples[1].reads==256 && npa_samples[1].efi[3]==(EFI_ERROR_BIT|7u));
	npa_active_reply(0); assert(!strcmp(code,"FAIL"));
	running_live=0; last_result="returned 19 0";
	for (unsigned i=0;i<300;i++) npa_active_poll(0);
	npa_active_reply(0);
	assert(!strcmp(code,"OKAY") && !strcmp(reply,"active@1 reads=1 ipa=+ cx=- mx=? gx=E"));
	npa_active_reply(1);
	assert(!strcmp(reply,"active@256 reads=256 ipa=+ cx=- mx=? gx=E"));
	npa_active_log();
	assert(queries==8 && locates==1 && logs==10);
	begin();
	npa_ufs_reads=263; npa_active_poll(0);
	npa_active_reply(0); assert(!strcmp(code,"FAIL") && strstr(reply,"first read missed"));
	npa_active_reply(1); assert(!strcmp(code,"OKAY") && strstr(reply,"reads=263"));
	assert(queries==12);
	begin();
	npa_ufs_reads=1; npa_active_poll(1);
	npa_ufs_reads=256; npa_active_poll(1);
	assert(queries==12);
	npa_active_reply(0); assert(!strcmp(code,"FAIL") && strstr(reply,"IRQs masked"));
	begin();
	npa_active_reply(1); assert(!strcmp(code,"FAIL") && strstr(reply,"threshold unreached"));
	protocol.revision++; begin(); npa_ufs_reads=1; npa_active_poll(0);
	npa_active_reply(0); assert(!strcmp(code,"FAIL") && strstr(reply,"NPA ABI unavailable"));
	assert(queries==12);
	puts("PASS active UFS model: both thresholds, saved read counts, no repeated queries, live reply gating, IRQ mask, missed/absent thresholds and bad ABI");
}
