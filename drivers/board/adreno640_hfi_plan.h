/* SPDX-License-Identifier: APSL-2.0
 * Shared HakiOS HFI layout and vote encoding. See cepheus/a640/HFI-PLAN.md
 * for the pinned donor, firmware ABI and board OPP sources.
 */
#ifndef HAKIOS_ADRENO640_HFI_PLAN_H
#define HAKIOS_ADRENO640_HFI_PLAN_H

struct hfi_perf_table {
	uint32_t header, gpu_levels, gmu_levels;
	struct {
		uint32_t vote, acd, khz;
	} gpu[16];
	struct {
		uint32_t vote, khz;
	} gmu[4];
};
/*
 * A vote for a level of a supply: the level, its place in RPMh's list for the rail, and the place
 * of the level the memories' rail must have with it (vendor's setup_volt_dependency_tbl).
 */
static bool
rail_vote(uint32_t level, const uint16_t *rail, unsigned rail_levels, const uint16_t *mx, unsigned mx_levels, uint32_t *vote)
{
	unsigned at, with = 0;

	for (at = 0; at < rail_levels && rail[at] < level; at++) {
	}
	if (at == rail_levels || mx_levels == 0) {
		return false;
	}
	while (with + 1 < mx_levels && mx[with] < rail[at]) {
		with++;
	}
	*vote = (uint32_t)rail[at] << 16 | with << 8 | at;
	return true;
}


/* Only the operating points present in both cepheus SM8150 v2 speed bins. */
static const struct { uint32_t khz, level; } a640_gpu_opp[] = {
	{ 0, 0 }, { 257000, 64 }, { 345000, 128 }, { 427000, 192 },
	{ 499200, 224 }, { 585000, 256 }
};
enum { A640_ARC_GFX, A640_ARC_CX, A640_ARC_MX, A640_ARC_COUNT };
/* Each wire index is one byte. The count can include index 255. */
struct a640_arc_rail {
	unsigned count;
	uint16_t levels[256];
};

_Static_assert(sizeof(struct hfi_perf_table) == 59 * sizeof(uint32_t), "HFI perf table ABI");

static bool
adreno640_build_perf(const struct a640_arc_rail rails[A640_ARC_COUNT], struct hfi_perf_table *result)
{
	const unsigned gpu_count = sizeof(a640_gpu_opp) / sizeof(a640_gpu_opp[0]);
	const struct a640_arc_rail *gfx = &rails[A640_ARC_GFX], *cx = &rails[A640_ARC_CX], *mx = &rails[A640_ARC_MX];
	struct hfi_perf_table perf = { .gpu_levels = gpu_count, .gmu_levels = 2 };

	for (unsigned r = 0; r < A640_ARC_COUNT; r++) {
		if (rails[r].count < 2 || rails[r].count > 256 || rails[r].levels[0] != 0) {
			return false;
		}
		for (unsigned i = 1; i < rails[r].count; i++) {
			if (!rails[r].levels[i] || rails[r].levels[i] < rails[r].levels[i - 1]) {
				return false;
			}
		}
	}
	if (gfx->count < gpu_count) {
		return false;
	}
	for (unsigned i = 0; i < gpu_count; i++) {
		perf.gpu[i].khz = a640_gpu_opp[i].khz;
		perf.gpu[i].acd = 0xffffffff;
		if (!rail_vote(a640_gpu_opp[i].level, gfx->levels, gfx->count, mx->levels, mx->count,
		    &perf.gpu[i].vote)) {
			return false;
		}
	}
	perf.gmu[1].khz = 200000;
	if (!rail_vote(48, cx->levels, cx->count, mx->levels, mx->count, &perf.gmu[1].vote)) {
		return false;
	}
	/* Header stays zero until a transport assigns the sequence number. */
	*result = perf;
	return true;
}

#endif
