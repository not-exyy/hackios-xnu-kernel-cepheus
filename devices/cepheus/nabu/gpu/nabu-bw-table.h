/* SPDX-License-Identifier: APSL-2.0
 * Nabu's MC0/SH0/ACV bandwidth intent adapted to the cepheus GMU voter.
 * No APPS RSC, QMP, UFS or CPU votes. See BW-20261224.md for sources.
 */
static const uint32_t v640_ib_kbps[] = {
	0, 795000, 1195000, 1799000, 2183000, 2719000,
	3067000, 4063000, 5407000, 6215000, 7211000, 8363000
};

/* Max of the two stock defaults, inside BOTH allowed bus ranges. */
static const uint32_t v640_bw_row[] = { 0, 3, 4, 6, 9, 11 };
static bool v640_bw_accepted;

struct v640_bcm {
	uint32_t unit;
	uint16_t width;
	uint8_t vcd;
};

static bool
v640_bw_make(struct v640_hfi_bw *bw, const struct v640_bcm *b)
{
	const uint32_t commit = 1u << 30, valid = 1u << 29;
	if (bw->ddr_commands != 3 || bw->cnoc_commands != 1 || bw->cnoc_wait != 1 ||
	    bw->cnoc_address[0] != 0x500a8 || bw->cnoc_data[0][0] != commit ||
	    bw->cnoc_data[1][0] != (commit | valid | 1) ||
	    bw->ddr_address[0] != 0x5003c || bw->ddr_address[1] != 0x50000 ||
	    bw->ddr_address[2] != 0x5000c || (b[0].vcd == b[2].vcd && b[0].vcd != b[1].vcd))
		return false;
	bw->levels = sizeof(v640_ib_kbps) / sizeof(v640_ib_kbps[0]);
	bw->ddr_wait = 0;
	for (unsigned j = 0; j < 3; j++) {
		const uint32_t last = j == 2 || b[j].vcd != b[j + 1].vcd;
		const uint32_t flags = last ? commit : 0;
		if (last)
			bw->ddr_wait |= 1u << j;
		if (j < 2 && (!b[j].unit || !b[j].width || b[j].width > 256))
			return false;
		bw->ddr_data[0][j] = flags;
		for (unsigned i = 1; i < bw->levels; i++) {
			/* SM8150 ACV enable mask. A640 has zero average, peak in Y.
			 * Use the per-BCM scale from the live firmware, not a DDR PLL. */
			uint64_t peak = 8;
			if (j != 2) {
				const uint32_t bus_bytes = j == 0 ? 16 : 4;
				peak = (uint64_t)v640_ib_kbps[i] * b[j].width / bus_bytes;
				peak = peak * 1000 / b[j].unit;
				if (!peak) peak = 1;
				if (peak > 0x3fff) peak = 0x3fff;
			}
			bw->ddr_data[i][j] = flags | valid | (uint32_t)peak;
		}
	}
	return true;
}

static bool
v640_bw_prepare(const struct cmd_db_header *db, uint32_t size, struct v640_hfi_bw *bw)
{
	static const char *const names[3] = { "SH0", "MC0", "ACV" };
	struct v640_bcm b[3] = { 0 };
	v640_bw_accepted = false;
	for (unsigned i = 0; i < 3; ++i) {
		unsigned slave = 0, len = 0;
		const struct cmd_db_entry *e = darwin_cmd_db_find(db, size, names[i], CMD_DB_BCM, &slave);
		if (!e || e->address != bw->ddr_address[i])
			return false;
		const uint8_t *p = darwin_cmd_db_data(db, size, slave, e, &len);
		if (!p || len < 7)
			return false;
		b[i].unit = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
		b[i].width = (uint16_t)(p[4] | p[5] << 8);
		b[i].vcd = p[6];
		printf("nabu-bw: %s addr=%#x unit=%u width=%u vcd=%u\n",
		    names[i], e->address, b[i].unit, (unsigned)b[i].width, (unsigned)b[i].vcd);
	}
	if (!v640_bw_make(bw, b))
		return false;
	for (unsigned i = 0; i < bw->levels; ++i)
		printf("nabu-bw: index=%u ib_kbps=%u sh=%#x mc=%#x acv=%#x wait=%#x\n",
		    i, v640_ib_kbps[i], bw->ddr_data[i][0], bw->ddr_data[i][1], bw->ddr_data[i][2], bw->ddr_wait);
	return true;
}

