/* SPDX-License-Identifier: APSL-2.0
 * Adapted for cepheus on 2026-12-24 from hxfuxyy/iPadOS-nabu d625f98,
 * drivers/board/adreno_a640.h and adreno.c. Register numbers in dwords.
 * Tables based on Linux a6xx_catalog.c (a640_hwcg, a630_protect).
 * Validate payload room separately for the smaller Mi 9 SQE allocation.
 */
struct v640_reg_value { uint32_t reg, value; };
static const struct v640_reg_value v640_hwcg[] = {
	{ 0x0b0, 0x02222222 }, { 0x0b4, 0x02222220 }, { 0x0b8, 0x00000080 }, { 0x0bc, 0x0000f3cf },
	{ 0x0c0, 0x02222222 }, { 0x0c4, 0x22222222 }, { 0x0c8, 0x22222222 }, { 0x0cc, 0x00022222 },
	{ 0x0d0, 0x11111111 }, { 0x0d4, 0x11111111 }, { 0x0d8, 0x11111111 }, { 0x0dc, 0x00011111 },
	{ 0x0e0, 0x77777777 }, { 0x0e4, 0x77777777 }, { 0x0e8, 0x77777777 }, { 0x0ec, 0x00077777 },
	{ 0x0f0, 0x22222222 }, { 0x0f4, 0x01002222 }, { 0x0f8, 0x00002220 }, { 0x100, 0x00040f00 },
	{ 0x104, 0x05222022 }, { 0x105, 0x00005555 }, { 0x106, 0x00000011 }, { 0x107, 0x00445044 },
	{ 0x108, 0x04222222 }, { 0x111, 0x00002222 }, { 0x114, 0x00222222 }, { 0x117, 0x00000002 },
	{ 0x11b, 0x00002222 }, { 0x109, 0x00004000 }, { 0x112, 0x00002222 }, { 0x115, 0x00000200 },
	{ 0x11c, 0x00000000 }, { 0x10a, 0x00000000 }, { 0x113, 0x00000000 }, { 0x116, 0x04104004 },
	{ 0x11d, 0x00000000 }, { 0x120, 0x00000222 }, { 0x121, 0x00000111 }, { 0x122, 0x00000000 },
	{ 0x10b, 0x22222222 }, { 0x110, 0x00000004 }, { 0x10f, 0x00000002 }, { 0x533, 0x00000182 },
	{ 0x044, 0x00000000 }, { 0x042, 0x00000000 }, { 0x118, 0x00000222 }, { 0x119, 0x00000111 },
	{ 0x11a, 0x00000555 },
};
#define A640_RO(reg, len) (((uint32_t)(len) << 18) | (reg))
#define A640_NO(reg, len) (0x80000000u | A640_RO(reg, len))
static const uint32_t v640_protect[] = {
	A640_RO(0x00000, 0x04ff), A640_RO(0x00501, 0x0005), A640_RO(0x0050b, 0x02f4),
	A640_NO(0x0050e, 0), A640_NO(0x00510, 0), A640_NO(0x00534, 0),
	A640_NO(0x00800, 0x0082), A640_NO(0x008a0, 0x0008), A640_NO(0x008ab, 0x0024),
	A640_RO(0x008de, 0x00ae), A640_NO(0x00900, 0x004d), A640_NO(0x0098d, 0x0272),
	A640_NO(0x00e00, 1), A640_NO(0x00e03, 0x000c), A640_NO(0x03c00, 0x00c3),
	A640_RO(0x03cc4, 0x1fff), A640_NO(0x08630, 0x01cf), A640_NO(0x08e00, 0),
	A640_NO(0x08e08, 0), A640_NO(0x08e50, 0x001f), A640_NO(0x09624, 0x01db),
	A640_NO(0x09e70, 1), A640_NO(0x09e78, 0x0187), A640_NO(0x0a630, 0x01cf),
	A640_NO(0x0ae02, 0), A640_NO(0x0ae50, 0x032f), A640_NO(0x0b604, 0),
	A640_NO(0x0be02, 1), A640_NO(0x0be20, 0x17df), A640_NO(0x0f000, 0x0bff),
	A640_RO(0x0fc00, 0x1fff), A640_NO(0x11c00, 0),
};
#undef A640_RO
#undef A640_NO

static inline bool
v640_sqe_valid(const uint8_t *file, uint64_t size, uint64_t room)
{
	uint32_t version, patch;
	if (file == NULL || size < 16 || size > 0x40000 || size - 4 > room || (size & 3)) { return false; }

	memcpy(&version, file + 4, 4);
	memcpy(&patch, file + 12, 4);
	return (version & 0xfff) >= 0x190 || ((version & 0xf) == 0xa && (patch & 0xf) >= 1);
}


/* Called after GX OOB and successful ZAP, before starting the SQE.
 * All addresses use the already mapped Mi 9 windows, unlike the donor's
 * separate mappings. The owner of clocks, HFI and power remains RX2. */
static bool
v640_nabu_core(uint32_t mode)
{
	uint32_t opt = 0;
	if (mode != 7 || !PE_parse_boot_argn("a640_nabu", &opt, sizeof(opt)) || opt != 1)
		return true;

	const uint32_t gx = 0x02c00000u, gmu_base = 0x02c6a000u;
	uint32_t status = v640_rx_read(0x02c7e340u);
	uint32_t gdscr = v640_rx_read(0x02c9100cu);
	if (v640_io_failed || (status & 0xc0) || gdscr == UINT32_MAX || !(gdscr & 0x80000000u))
		return false;
	uint32_t sp = v640_rx_read(gmu_base + 4 * 0x80);
	if (v640_io_failed || sp == UINT32_MAX || !(sp & 1u))
		return false;
	v640_rx_write(gmu_base + 4 * 0x9309, 0x20202);
	v640_rx_write(gmu_base + 4 * 0x930a, 0x10111);
	v640_rx_write(gmu_base + 4 * 0x930b, 0x5555);
	v640_rx_write(gmu_base + 4 * 0x80, sp & ~1u);
	for (unsigned i = 0; i < sizeof(v640_hwcg) / sizeof(v640_hwcg[0]); ++i)
		v640_rx_write(gx + 4 * v640_hwcg[i].reg, v640_hwcg[i].value);
	v640_rx_write(gmu_base + 4 * 0x80, sp);
	v640_rx_write(gx + 4 * 0xae, 0x8aa8aa82);
	v640_rx_write(gx + 4 * 0x084f, 0xb);
	for (unsigned i = 0; i < sizeof(v640_protect) / sizeof(v640_protect[0]); ++i)
		v640_rx_write(gx + 4 * (0x0850 + i), v640_protect[i]);
	if (v640_io_failed)
		return false;
	printf("adreno: A640 nabu HWCG and CP protection programmed\n");
	return true;
}
