/* Host-only synthetic command database. No board IO. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define DARWIN_CMD_DB_FREESTANDING
#include "cmd_db.h"
static bool verbose = true;
#define say(...) do { if (verbose) printf(__VA_ARGS__); } while (0)
#include "venus-power.h"

int main(void)
{
	static const char ids[][9] = {
		"cx.lvl", "mx.lvl", "mmcx.lvl",
		"SH5", "SH2", "SN15", "SN3", "CN0", "MM3", "MM2", "SH0", "MC0", "ACV"
	};
	_Alignas(struct cmd_db_header) uint8_t bytes[sizeof(struct cmd_db_header) +
	    13 * (sizeof(struct cmd_db_entry) + 8)] = { 0 };
	struct cmd_db_header *db = (void *)bytes;
	struct cmd_db_entry *entries = (void *)db->data;
	uint8_t (*aux)[8] = (void *)(entries + 13);
	const unsigned n = sizeof(bytes);
	memcpy(db->magic, "\xdb\x30\x03\x0c", 4);
	db->slave[0] = (struct cmd_db_slave){ .id = CMD_DB_ARC, .count = 3, .data_offset = 13 * sizeof(*entries) };
	db->slave[1] = (struct cmd_db_slave){ .id = CMD_DB_BCM, .count = 10, .header_offset = 3 * sizeof(*entries),
	    .data_offset = db->slave[0].data_offset };
	for (unsigned i = 0; i < 13; i++) {
		memcpy(entries[i].id, ids[i], 8);
		entries[i].address = i < 3 ? 0x30000 + 16 * i : 0x50000 + 4 * (i - 3);
		entries[i].offset = i * 8;
		entries[i].length = 8;
		if (i < 3)
			memcpy(aux[i], (uint8_t[]){0,0,16,0,128,0,0,0}, 8);
		else if (i != 12)
			memcpy(aux[i], (uint8_t[]){0x40,0x42,0x0f,0,4,0,6,0}, 8);
	}
	uint8_t before[sizeof(bytes)];
	memcpy(before, bytes, n);
	assert(venus_power_survey(db, n) == 0);
	verbose = false;
	assert(!memcmp(before, bytes, n));
	assert(venus_power_survey(NULL, 0) == 0x1fff);
	assert(venus_power_survey((const void *)(bytes + 1), n - 1) == 0x1fff);
	for (unsigned i = 0; i < n; i++)
		assert(venus_power_survey(db, i));
	for (unsigned i = 0; i < 13; i++) {
		entries[i].length = 0;
		assert(venus_power_survey(db, n) == 1u << i);
		entries[i].length = 8;
	}
	aux[2][4] = 15;
	assert(venus_power_survey(db, n) == 4);
	aux[2][4] = 128;
	aux[8][4] = 0;
	assert(venus_power_survey(db, n) == 1u << 8);
	aux[8][4] = 4;
	memcpy(entries[8].id, entries[9].id, 8);
	assert(venus_power_survey(db, n) == 3u << 8);
	memcpy(entries[8].id, ids[8], 8);
	entries[8].address = entries[9].address;
	assert(venus_power_survey(db, n) == 3u << 8);
	db->slave[1].header_offset++;
	assert(venus_power_survey(db, n) == 0x1fff);
	puts("Venus power command DB tests passed");
}
