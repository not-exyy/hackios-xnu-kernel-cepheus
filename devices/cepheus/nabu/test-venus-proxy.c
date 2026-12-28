/* Synthetic ACTIVE registers with the measured cepheus metadata. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define DARWIN_CMD_DB_FREESTANDING
#include "cmd_db.h"
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
#include "venus-power.h"

enum rpmh_sent { RPMH_DONE, RPMH_NOT_SENT, RPMH_TIMEOUT };
static bool leaving, locked;
static uint32_t live[13], trace[8];
static unsigned writes, fail, lost;
static struct cmd_db_header *cmd_db;
static uint32_t cmd_db_bytes;
static void darwin_rpmh_lock(void) { assert(!locked); locked = true; }
static void darwin_rpmh_unlock(void) { assert(locked); locked = false; }
static enum rpmh_sent rpmh_transfer_locked(unsigned, const uint32_t *, const uint32_t *, uint32_t *);
#define VENUS_PROXY_TEST
#include "venus-bus.h"
#include "venus-proxy.h"

static enum rpmh_sent
rpmh_transfer_locked(unsigned count, const uint32_t *p, const uint32_t *value, uint32_t *result)
{
	assert(count == 1 && locked && (value == NULL) != (result == NULL));
	unsigned i = (unsigned)(p - venus_bus_addr);
	assert(i < 13);
	if (result) *result = live[i];
	else {
		assert((i == 8 || i == 9) && (*value & VENUS_COMMIT) && writes < 8);
		trace[writes++] = i;
		if (writes == fail) return RPMH_NOT_SENT;
		live[i] = *value & ~VENUS_COMMIT;
		if (writes == lost) return RPMH_TIMEOUT;
	}
	return RPMH_DONE;
}

int main(void)
{
	_Alignas(struct cmd_db_header) uint8_t bytes[sizeof(*cmd_db) + 10 * (sizeof(struct cmd_db_entry)+8)] = {0};
	(void)venus_power_survey;
	cmd_db = (void *)bytes;
	cmd_db_bytes = sizeof(bytes);
	struct cmd_db_entry *e = (void *)cmd_db->data;
	memcpy(cmd_db->magic, "\xdb\x30\x03\x0c", 4);
	cmd_db->slave[0] = (struct cmd_db_slave){.id=CMD_DB_BCM,.count=10,.data_offset=10*sizeof(*e)};
	uint8_t (*aux)[8] = (void *)(e + 10);
	uint32_t units[] = {3910000,3910000,530000,530000,20000,1670000,1670000,3910000,2050000,1};
	unsigned width[] = {32,8,8,8,4,32,32,64,16,0}, vcd[] = {1,1,3,3,5,4,4,1,0,11};
	for (unsigned i = 0; i < 10; i++) {
		strcpy((char *)e[i].id, venus_bus_name[i+3]);
		e[i].address = venus_bus_addr[i+3];
		e[i].offset = i * 8;
		e[i].length = 8;
		memcpy(aux[i], &units[i], 4);
		aux[i][4] = width[i];
		aux[i][6] = vcd[i];
	}
	struct venus_active a = {.raw = {6,4,5,0x2089844b,0x20000067,0x200002f3,0x200002f3,
	    0x20003fff,0,0,0x233d13fc,0x262d661d,0x20000008}};
	memcpy(live,a.raw,sizeof(live));
	assert(venus_mm(true,&a,false) && !locked && writes == 2 && trace[0] == 9 && trace[1] == 8);
	assert(!venus_mm(true,&a,false) && live[9] == 0x200040b6 && live[8] == live[9]);
	assert(venus_mm(false,&a,false) && trace[2] == 8 && trace[3] == 9 && !memcmp(live,a.raw,sizeof(live)));
	writes = 0;
	assert(venus_mm(true,&a,true) && live[9] == 0x23d200b6 && live[8] == live[9]);
	assert(venus_mm(false,&a,true) && !memcmp(live,a.raw,sizeof(live)));
	writes = 0;
	for (unsigned i = 0; i < 13; i++) {
		live[i]++;
		assert(!venus_mm(true,&a,false) && !writes && !locked);
		live[i]--;
	}
	aux[5][4]++;
	assert(!venus_mm(true,&a,false) && !writes);
	aux[5][4]--;
	fail = 2;
	assert(!venus_mm(true,&a,false) && venus_path.held == 1 && venus_mm(false,&a,false));
	assert(!memcmp(live,a.raw,sizeof(live)));
	lost = writes + 1;
	assert(!venus_mm(true,&a,false) && venus_path.uncertain && !venus_mm(false,&a,false) && !locked);
	puts("Venus MM2/MM3 metadata, contention, interrupted and lost requests passed");
}
