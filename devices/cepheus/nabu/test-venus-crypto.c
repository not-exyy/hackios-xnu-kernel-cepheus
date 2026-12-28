/* Host model, no RPMh or SCM. Build with -I pointing at drivers/board. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define DARWIN_CMD_DB_FREESTANDING
#include "cmd_db.h"
static char trace[4096];
static size_t used;
#define say(...) do { int n = snprintf(trace + used, sizeof(trace)-used, __VA_ARGS__); \
	assert(n >= 0 && (size_t)n < sizeof(trace)-used); used += (size_t)n; } while (0)
#include "venus-power.h"

static const uint32_t venus_bus_addr[] = {
	0x30000, 0x30010, 0x30080, 0x50028, 0x50034, 0x5007c, 0x5004c, 0x500a8,
	0x50090, 0x5008c, 0x5003c, 0x50000, 0x5000c
};
enum { VENUS_NRES = sizeof(venus_bus_addr) / sizeof(*venus_bus_addr),
       RSC_PHYS = 0x18220000, RSC_TCS_BASE = 0xd00, rsc = 1 };
static uint32_t venus_crypto_addr[3], active[3], writes[16], nw, denied, timeout, failread, nr;
static const uint32_t measured[] = {0x500a0,0x5006c,0x50078,0x5010c};
static uint32_t commands[16];
static bool leaving, locked;
static bool sm8150(void) { return true; }
static bool PE_parse_boot_argn(const char *arg, uint64_t *v, size_t size)
{
	assert(!strcmp(arg,"gpu_lease_pa") && size == 8); *v = 1; return true;
}
static bool camera_rx2_held(uint64_t lease) { assert(!locked); return lease == 1; }
static void darwin_rpmh_lock(void) { assert(!locked); locked = true; }
static void darwin_rpmh_unlock(void) { assert(locked); locked = false; }

enum rpmh_sent { RPMH_NOT_SENT, RPMH_NO_ANSWER, RPMH_DONE };
static enum rpmh_sent rpmh_transfer_locked(unsigned n, const uint32_t *a, const uint32_t *v, uint32_t *r)
{
	assert(locked && n == 1);
	unsigned i;
	for (i = 0; i < 3 && a != &venus_crypto_addr[i]; i++) {}
	assert(i < 3 && *a == measured[i]);
	if (r) {
		assert(!v);
		if (++nr == failread) return RPMH_NO_ANSWER;
		*r = active[i];
		return RPMH_DONE;
	}
	assert(v && (*v & 0x40000000u) && nw < 16);
	commands[nw] = *v;
	writes[nw++] = i + (*v == 0x40000000 ? 10 : 0);
	if (nw == denied) return RPMH_NOT_SENT;
	active[i] = *v & ~0x40000000u;
	return nw == timeout ? RPMH_NO_ANSWER : RPMH_DONE;
}

_Alignas(struct cmd_db_header) static uint8_t bytes[sizeof(struct cmd_db_header) +
    4 * (sizeof(struct cmd_db_entry) + 8)];
static struct cmd_db_header *cmd_db = (void *)bytes;
static uint32_t cmd_db_bytes = sizeof(bytes);
#include "venus-crypto.h"
static void clear(void)
{
	assert(!locked && !venus_crypto.owned && !venus_crypto.held);
	nw = denied = timeout = failread = nr = 0;
	used = 0; trace[0] = 0;
	memset(active,0,sizeof(active));
}
int main(void)
{
	struct cmd_db_entry *e = (void *)cmd_db->data;
	uint8_t (*aux)[8] = (void *)(e+4);
	memcpy(cmd_db->magic,"\xdb\x30\x03\x0c",4);
	cmd_db->slave[0] = (struct cmd_db_slave){ .id = CMD_DB_BCM, .count = 4,
	    .data_offset = 4 * sizeof(*e) };
	for (unsigned i = 0; i < 4; i++) {
		strcpy(e[i].id,i < 3 ? venus_crypto_name[i] : "peer");
		e[i].address = measured[i];
		e[i].length = 8; e[i].offset = 8*i;
		uint32_t unit = i ? 530000u : 6802u;
		memcpy(aux[i],&unit,4);
		aux[i][4] = i ? 16 : 8;
		aux[i][6] = i ? 3 : 6;
	}
	assert(venus_power_survey(NULL,0) == 0x1fff);
	assert(!venus_crypto_hold() && venus_crypto_release());
	assert(venus_crypto_read() && nr == 6 && !nw);
	assert(venus_crypto.want[0] == 0x2fffffffu);
	assert(venus_crypto.want[1] == 0x20b99d02u);
	assert(venus_crypto_hold() && !venus_crypto_hold() && !venus_crypto_read());
	assert(venus_crypto_release() && venus_crypto_release() && nw == 6);
	assert(!memcmp(writes,(uint32_t[]){2,1,0,10,11,12},6*sizeof(uint32_t)));
	assert(!active[0] && !active[1] && !active[2]);
	for (unsigned i = 1; i <= 3; i++) {
		clear(); timeout = i;
		assert(venus_crypto_read() && !venus_crypto_hold() && venus_crypto_release());
		assert(!active[0] && !active[1] && !active[2]);
		clear(); denied = i;
		assert(venus_crypto_read() && !venus_crypto_hold() && venus_crypto_release());
		assert(!active[0] && !active[1] && !active[2]);
	}
	for (unsigned i = 1; i <= 15; i++) {
		clear(); failread = i;
		assert(!venus_crypto_read() || !venus_crypto_hold());
		assert(venus_crypto_release() && !active[0] && !active[1] && !active[2]);
	}
	clear(); active[1] = 0x2fffffffu;
	assert(venus_crypto_read() && venus_crypto_hold() && venus_crypto_release());
	assert(nw == 4 && active[1] == 0x2fffffffu);
	clear(); active[0] = 0x20000001;
	assert(venus_crypto_read() && !venus_crypto_hold() && !nw);
	clear(); assert(venus_crypto_read()); active[1] = 0x2fffffffu;
	assert(!venus_crypto_hold() && !nw);
	clear(); assert(venus_crypto_read() && venus_crypto_hold());
	active[0]++;
	assert(!venus_crypto_release() && nw == 3 && venus_crypto.owned == 7);
	active[0]--; timeout = 4;
	assert(!venus_crypto_release() && venus_crypto.owned && !active[0]);
	assert(venus_crypto_release() && nw == 6);
	clear(); active[2] = 0x213c44f1;
	assert(venus_crypto_read() && venus_crypto_hold());
	assert(active[2] == 0x21f61d02 && active[1] == 0x20b99d02 && active[0] == 0x2fffffff);
	assert(venus_crypto_release() && nw == 6 && active[2] == 0x213c44f1);
	assert(!memcmp(commands,(uint32_t[]){0x61f61d02,0x60b99d02,0x6fffffff,0x40000000,
	    0x40000000,0x613c44f1}, 6*sizeof(uint32_t)));
	for (unsigned i = 1; i <= 6; i++) {
		clear(); active[2] = 0x213c44f1; timeout = i;
		assert(venus_crypto_read() && venus_crypto_hold() == (i > 3));
		if (i > 3) assert(!venus_crypto_release());
		assert(venus_crypto_release() && !active[0] && !active[1] && active[2] == 0x213c44f1);
	}
	for (unsigned i = 1; i <= 21; i++) {
		clear(); active[2] = 0x213c44f1; failread = i;
		assert((venus_crypto_read() && venus_crypto_hold()) == (i > 15));
		if (i > 15) assert(!venus_crypto_release());
		assert(venus_crypto_release() && !active[0] && !active[1] && active[2] == 0x213c44f1);
	}
	for (unsigned i = 0; i < 2; i++) {
		clear(); active[2] = 0x213c44f1; active[i] = 0x2fffffffu;
		assert(venus_crypto_read() && !venus_crypto_hold() && !nw);
	}
	clear(); active[2] = 0x213c44f2;
	assert(venus_crypto_read() && !venus_crypto_hold() && !nw);
	clear(); active[2] = 0x213c44f1;
	assert(venus_crypto_read() && venus_crypto_hold());
	active[2] = 0;
	assert(!venus_crypto_release() && venus_crypto.owned == 4 && nw == 5 && !active[2]);
	active[2] = 0x21f61d02;
	assert(venus_crypto_release() && active[2] == 0x213c44f1 && nw == 6);
	clear(); leaving = true; assert(!venus_crypto_read() && strstr(trace,"refused=rsc_or_exit"));
	leaving = false;
	clear(); e[3].address = e[0].address; assert(!venus_crypto_read());
	assert(strstr(trace,"bcm=CE0 refused=alias") && nr == 4 && !venus_crypto_hold());
	clear(); e[3].address = measured[3]; e[0].address = 0x5003c; assert(!venus_crypto_read());
	assert(strstr(trace,"bcm=CE0 refused=alias") && nr == 4);
	clear(); e[0].address = measured[0]; e[0].id[0] = 'Z';
	assert(!venus_crypto_read() && nr == 4 && strstr(trace,"bcm=CE0 refused=missing_or_duplicate"));
	clear(); e[0].id[0] = 'C'; aux[0][4] = 0; assert(!venus_crypto_read());
	assert(strstr(trace,"refused=scale") && nr == 6 && !venus_crypto_hold());
	clear();
	aux[0][4] = 8; memset(aux[0],0,4); assert(!venus_crypto_read());
	assert(strstr(trace,"refused=scale") && nr == 6 && !venus_crypto_hold());
	clear(); aux[0][0] = 1; assert(!venus_crypto_read());
	assert(strstr(trace,"refused=profile") && nr == 6 && !venus_crypto_hold());
	assert(!nw && !locked);
	puts("Venus PAS crypto path: synthetic metadata, order, contention and rollback passed");
}
