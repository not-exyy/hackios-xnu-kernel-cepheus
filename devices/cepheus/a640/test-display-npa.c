/* Host-only test, using the real loader formatter and simulated NPA services. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "efi.h"
#define memcpy loader_memcpy
#define memmove loader_memmove
#define memset loader_memset
#define memcmp loader_memcmp
#include "src/base.c"
#undef memcpy
#undef memmove
#undef memset
#undef memcmp

static const struct platform { const char *name; } board = { "cepheus" };
static const struct platform *PLAT = &board;
static const char *last_result = "idle";
static int running_live, cores_left_on, locates;
static uint64_t npa_ufs_reads;
static char reply[61];
static const char *code;
static int starts_with(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }
static void fb_reply(const char *c, const char *msg)
{
	assert(strlen(msg) <= 60);
	strcpy(reply, msg);
	code = c;
}
#include "display-npa.h"

static struct display_npa_protocol proto;
static int group, avail_count, query_count;
static const char *const expected[2][3] = {
	{ "/pmic/client/disp_prim", "/pmic/client/disp_prim_amoled", "/pmic/client/disp_prim_amoled_f11" },
	{ "/arc/client/rail_mmcx", "/arc/client/rail_cx", "/arc/client/rail_mx" }
};
struct answer { efi_status ae, qe; uint32_t a, q, t, v; };
static struct answer answers[3];
static efi_status locate(const efi_guid *g, void *reg, void **out)
{
	static const efi_guid want = { 0x79d6c870, 0x725e, 0x489e, { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 } };
	assert(!reg && !memcmp(g, &want, sizeof(*g)));
	*out = &proto;
	locates++;
	return 0;
}
static efi_status available(const char *name, uint32_t *st)
{
	int i = avail_count++ % 3;
	assert(!strcmp(name, expected[group][i]) && *st == UINT32_MAX);
	*st = answers[i].a;
	return answers[i].ae;
}
static efi_status query(const char *name, uint32_t id, struct display_npa_result *r, uint32_t *st)
{
	int i = (avail_count - 1) % 3;
	assert(!strcmp(name, expected[group][i]) && id == 0 && *st == UINT32_MAX && r->type == UINT32_MAX);
	assert(!answers[i].a && !answers[i].ae);
	query_count++;
	*st = answers[i].q;
	r->type = answers[i].t;
	r->data.state = answers[i].v;
	return answers[i].qe;
}
static void check(int arc, const char *want, int queries)
{
	int before = query_count;
	group = arc;
	display_npa(arc);
	assert(str_eq(code, "OKAY") && str_eq(reply, want) && query_count == before + queries);
}
static void refuse(void)
{
	int before = locates;
	display_npa(0);
	assert(str_eq(code, "FAIL") && locates == before);
}
int main(void)
{
	efi_boot_services services = { .locate_protocol = locate };
	BS = &services;
	proto = (struct display_npa_protocol){ .revision=0x10002, .available=available, .by_name=query };
	answers[1].a=2; answers[2].v=UINT32_MAX;
	check(0, "i/0 p=0x0 a=absent f=0xffffffff", 2);
	running_live=1; refuse(); running_live=0;
	cores_left_on=1; refuse(); cores_left_on=0;
	PLAT=NULL; refuse(); PLAT=&board;
	last_result="returned 123 0"; refuse();
	npa_ufs_reads=UINT64_MAX; last_result="idle"; refuse();
	last_result="panic"; refuse(); last_result="returned 123 0";
	answers[0].v=answers[2].v=UINT32_MAX;
	answers[1]=(struct answer){ .v=UINT32_MAX };
	check(1, "r/ffffffffffffffff m=0xffffffff c=0xffffffff x=0xffffffff", 3);
	answers[0].a=UINT32_MAX; answers[1].q=UINT32_MAX; answers[2].t=UINT32_MAX;
	check(0, "r/ffffffffffffffff p=Affffffff a=Qffffffff f=Tffffffff", 2);
	answers[0].ae=EFI_ERROR_BIT; answers[1].qe=EFI_ERROR_BIT; answers[2].t=3;
	check(1, "r/ffffffffffffffff m=avail-efi c=query-efi x=T3", 2);
	int calls=avail_count;
	proto.revision++; display_npa(0); assert(str_eq(code,"FAIL"));
	proto.revision--; proto.by_name=NULL; display_npa(1); assert(str_eq(code,"FAIL") && avail_count==calls);
	puts("PASS exact 6 names, two quiescent phases, EFI/NPA/type guards, 57-byte maximum reply using actual RX2 formatter");
}
