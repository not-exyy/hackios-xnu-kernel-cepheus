/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "hfi-plan.h"

_Static_assert(offsetof(struct hfi_perf_table, gpu) == 3 * 4, "GX wire offset");
_Static_assert(offsetof(struct hfi_perf_table, gmu) == 51 * 4, "CX wire offset");

static void recorded_mi9_levels(void)
{
	/* Current phone kernel.log lines 66–103, and archived 150330-run.log lines 333–335. */
	const struct a640_arc_rail rails[] = {
		{ 11, { 0, 16, 48, 64, 128, 192, 224, 256, 320, 384, 416 } },
		{ 8, { 0, 16, 64, 128, 192, 256, 384, 416 } },
		{ 8, { 0, 16, 128, 192, 256, 320, 384, 416 } }
	};
	struct hfi_perf_table perf;
	const uint32_t expected[] = { 0, 0x00400203, 0x00800204, 0x00c00305, 0x00e00406, 0x01000407 };
	assert(adreno640_build_perf(rails, &perf));
	for (unsigned i = 0; i < 6; i++) {
		assert(perf.gpu[i].vote == expected[i]);
	}
	assert(perf.gmu[1].vote == 0x00400202);
}

int main(void)
{
	recorded_mi9_levels();
	/* Synthetic curves. Match the counts and upper bounds in the first Mi 9 log. */
	struct a640_arc_rail rails[] = {
		{ 11, { 0, 16, 48, 64, 96, 128, 192, 224, 256, 320, 416 } },
		{ 8, { 0, 48, 64, 128, 192, 256, 320, 416 } },
		{ 8, { 0, 32, 64, 128, 192, 224, 256, 416 } }
	};
	struct hfi_perf_table perf;
	const uint32_t gpu[] = { 0, 0x00400203, 0x00800305, 0x00c00406, 0x00e00507, 0x01000608 };
	const uint32_t khz[] = { 0, 257000, 345000, 427000, 499200, 585000 };
	assert(adreno640_build_perf(rails, &perf));
	assert(perf.header == 0 && perf.gpu_levels == 6 && perf.gmu_levels == 2);
	for (unsigned i = 0; i < perf.gpu_levels; i++) {
		assert(perf.gpu[i].khz == khz[i] && perf.gpu[i].vote == gpu[i] && perf.gpu[i].acd == UINT32_MAX);
	}
	assert(!perf.gmu[0].vote && !perf.gmu[0].khz);
	assert(perf.gmu[1].vote == 0x00300201 && perf.gmu[1].khz == 200000);
	for (unsigned i = perf.gpu_levels; i < 16; i++) {
		assert(!perf.gpu[i].vote && !perf.gpu[i].khz && !perf.gpu[i].acd);
	}
	assert(!perf.gmu[2].vote && !perf.gmu[2].khz && !perf.gmu[3].vote && !perf.gmu[3].khz);

	/* Round to the selected primary level first. Clamp MX at its highest index. */
	rails[A640_ARC_GFX].levels[3] = 80;
	rails[A640_ARC_MX].count = 4;
	assert(adreno640_build_perf(rails, &perf));
	assert(perf.gpu[1].vote == 0x00500303 && perf.gpu[5].vote == 0x01000308);
	struct hfi_perf_table before = perf;
	rails[A640_ARC_CX].levels[0] = 1;
	assert(!adreno640_build_perf(rails, &perf));
	rails[A640_ARC_CX].levels[0] = 0;
	rails[A640_ARC_CX].count = 257;
	assert(!adreno640_build_perf(rails, &perf));
	rails[A640_ARC_CX].count = 1;
	assert(!adreno640_build_perf(rails, &perf));
	rails[A640_ARC_CX].count = 2;
	rails[A640_ARC_CX].levels[1] = 31;
	assert(!adreno640_build_perf(rails, &perf));
	rails[A640_ARC_CX].levels[1] = 48;
	rails[A640_ARC_GFX].levels[6] = 100;
	assert(!adreno640_build_perf(rails, &perf));
	rails[A640_ARC_GFX].levels[6] = 192;
	rails[A640_ARC_GFX].count = 8;
	assert(!adreno640_build_perf(rails, &perf));
	assert(!memcmp(&before, &perf, sizeof(perf)));
	return 0;
}
