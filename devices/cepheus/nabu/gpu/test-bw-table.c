/* Host only. From the project root:
 * clang -std=c11 -Wall -Wextra -Werror -Ireferences/cepheus-darwin-nabu/drivers/board \
 *   cepheus/nabu/gpu/test-bw-table.c -o /tmp/test-bw-table && /tmp/test-bw-table
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DARWIN_CMD_DB_FREESTANDING
#include "cmd_db.h"

struct v640_hfi_bw {
	uint32_t header, levels, cnoc_commands, ddr_commands, cnoc_wait, ddr_wait;
	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
};
_Static_assert(sizeof(struct v640_hfi_bw) == 160 * sizeof(uint32_t), "BW_TABLE ABI");

/* Keep the driver's per-row debug output out of negative tests. */
#define printf(...) ((void)0)
#include "nabu-bw-table.h"
#undef printf

enum { BCM_COUNT = 3, AUX_BYTES = 7, BCM_SLAVE = 2,
       DB_SIZE = sizeof(struct cmd_db_header) + BCM_COUNT * (sizeof(struct cmd_db_entry) + AUX_BYTES) };

/* The zero-initialized BW_TABLE passed to v640_bw_prepare by native-sequence.h. */
static const struct v640_hfi_bw base = {
	.levels = 1, .cnoc_commands = 1, .ddr_commands = 3, .cnoc_wait = 1, .ddr_wait = 7,
	.cnoc_address = { 0x500a8 }, .cnoc_data = { { 0x40000000 }, { 0x60000001 } },
	.ddr_address = { 0x5003c, 0x50000, 0x5000c },
	.ddr_data = { { 0x40000000, 0x40000000, 0x40000000 } }
};

static struct cmd_db_header *db;
static struct cmd_db_entry *entry;
static uint8_t (*aux)[AUX_BYTES];

static void
fixture(void)
{
	/* Synthetic scales, not measurements. Packed records also exercise unaligned LE fields.
	 * SH0: width 7, unit 1,000,000. MC0: width 10, unit 2,000,000. ACV uses a mask. */
	static const uint8_t data[BCM_COUNT][AUX_BYTES] = {
		{ 0x40, 0x42, 0x0f, 0, 7, 0, 2 },
		{ 0x80, 0x84, 0x1e, 0, 10, 0, 3 },
		{ 1, 0, 0, 0, 1, 0, 7 }
	};
	static const char names[BCM_COUNT][8] = { "SH0", "MC0", "ACV" };
	memset(db, 0, DB_SIZE);
	memcpy(db->magic, "\xdb\x30\x03\x0c", 4);
	db->slave[BCM_SLAVE] = (struct cmd_db_slave) {
		.id = CMD_DB_BCM, .count = BCM_COUNT, .data_offset = BCM_COUNT * sizeof(*entry)
	};
	entry = (struct cmd_db_entry *)db->data;
	aux = (uint8_t (*)[AUX_BYTES])(db->data + db->slave[BCM_SLAVE].data_offset);
	memcpy(aux, data, sizeof(data));
	for (unsigned j = 0; j < BCM_COUNT; ++j) {
		memcpy(entry[j].id, names[j], sizeof(names[j]));
		entry[j].address = base.ddr_address[j];
		entry[j].offset = j * AUX_BYTES;
		entry[j].length = AUX_BYTES;
	}
}

static bool
prepare(struct v640_hfi_bw *bw, uint32_t size)
{
	v640_bw_accepted = true;
	bool ok = v640_bw_prepare(db, size, bw);
	assert(!v640_bw_accepted);  /* Only an HFI ACK may mark the table accepted. */
	return ok;
}

static void
check_table(uint8_t sh_vcd, uint8_t mc_vcd, uint8_t acv_vcd, uint32_t wait)
{
	/* Expected Y values calculated independently from the physical DT targets. */
	static const uint32_t sh[12] = { 0, 347, 522, 787, 955, 1189, 1341, 1777, 2365, 2719, 3154, 3658 };
	static const uint32_t mc[12] = { 0, 993, 1493, 2248, 2728, 3398, 3833, 5078, 6758, 7768, 9013, 10453 };
	struct v640_hfi_bw got = base, expected = base;
	fixture();
	aux[0][6] = sh_vcd;
	aux[1][6] = mc_vcd;
	aux[2][6] = acv_vcd;
	assert(prepare(&got, DB_SIZE));
	expected.levels = 12;
	expected.ddr_wait = wait;
	for (unsigned i = 0; i < 12; ++i) {
		const uint32_t y[3] = { sh[i], mc[i], i ? 8u : 0u };
		for (unsigned j = 0; j < 3; ++j) {
			uint32_t commit = wait & (1u << j) ? 0x40000000 : 0;
			expected.ddr_data[i][j] = commit | (i ? 0x20000000 : 0) | y[j];
		}
	}
	/* Includes OFF, all unused DDR rows and columns, and the complete CNOC area. */
	assert(!memcmp(&got, &expected, sizeof(got)));
}

static void
check_limits(void)
{
	struct v640_hfi_bw bw = base;
	fixture();
	memset(aux[0], 0xff, 4);  /* A nonzero request below one unit still votes 1. */
	aux[0][4] = 1;
	aux[1][4] = 0;
	aux[1][5] = 1;            /* width 256, enough to saturate every occupied row. */
	assert(prepare(&bw, DB_SIZE));
	for (unsigned i = 1; i < 12; ++i) {
		assert(bw.ddr_data[i][0] == 0x60000001);
		assert(bw.ddr_data[i][1] == 0x60003fff);
		assert(bw.ddr_data[i][2] == 0x60000008);
	}
}

static void
reject(struct v640_hfi_bw bw)
{
	assert(!prepare(&bw, DB_SIZE));
}

static void
check_invalid(void)
{
	struct v640_hfi_bw bw = base;
	fixture();
	assert(!prepare(&bw, DB_SIZE - 1));
	db->magic[0] = 0;
	reject(base);
	fixture();
	db->slave[BCM_SLAVE].id = CMD_DB_ARC;
	reject(base);
	fixture();
	aux[2][6] = aux[0][6];  /* SH0 and ACV separated within one VCD. */
	reject(base);
	for (unsigned j = 0; j < BCM_COUNT; ++j) {
		fixture();
		entry[j].id[0] = '?';
		reject(base);
		fixture();
		entry[j].length = 0;
		reject(base);
		entry[j].length = 6;
		reject(base);
		fixture();
		entry[j].offset = UINT16_MAX;
		reject(base);
		fixture();
		entry[j].address ^= 4;
		reject(base);
		bw = base;
		bw.ddr_address[j] = entry[j].address; /* Matching, but wrong for SM8150. */
		reject(bw);
		if (j == 2) continue;  /* ACV is a fixed vote. */
		fixture();
		memset(aux[j], 0, 4);
		reject(base);
		fixture();
		aux[j][4] = 0;
		reject(base);
		aux[j][4] = aux[j][5] = 1; /* width 257 */
		reject(base);
	}
	fixture();
	bw = base; bw.cnoc_address[0] ^= 4; reject(bw);
	bw = base; bw.cnoc_data[0][0] = 0; reject(bw);
	bw = base; bw.cnoc_data[1][0] ^= 1; reject(bw);
	bw = base; bw.cnoc_wait = 0; reject(bw);
	bw = base; bw.cnoc_commands = 2; reject(bw);
	bw = base; bw.ddr_commands = 2; reject(bw);
}

int
main(void)
{
	static const uint32_t rows[] = { 0, 3, 4, 6, 9, 11 };
	static const uint32_t kbps[] = { 0, 795000, 1195000, 1799000, 2183000, 2719000,
	    3067000, 4063000, 5407000, 6215000, 7211000, 8363000 };
	assert(sizeof(rows) == sizeof(v640_bw_row) && !memcmp(rows, v640_bw_row, sizeof(rows)));
	assert(sizeof(kbps) == sizeof(v640_ib_kbps) && !memcmp(kbps, v640_ib_kbps, sizeof(kbps)));
	db = malloc(DB_SIZE);
	assert(db);
	check_table(2, 3, 7, 7);
	check_table(2, 2, 7, 6);
	check_table(2, 7, 7, 5);
	check_table(2, 2, 2, 4);
	check_limits();
	check_invalid();
	free(db);
	puts("A640 BW_TABLE passed: 12 rows, VCD groups, limits, unused slots and invalid command DB");
	return 0;
}
