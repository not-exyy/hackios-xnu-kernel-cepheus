/* SPDX-License-Identifier: APSL-2.0
 * Native XNU offscreen diagnostic. Include after v640_cp_submit. Generate
 * native-render-stream.inc with prepare-native-render.py. Caller holds the
 * native graphics lease and owns the DMA allocation through cold reset.
 */
#ifndef CEPHEUS_A640_NATIVE_RENDER_H
#define CEPHEUS_A640_NATIVE_RENDER_H
#include "native-render-stream.inc"

enum {
	V640_RENDER_SIDE = 64, V640_RENDER_GUARD = 0x785a3c1e,
	V640_RENDER_CLEAR = 0xa5c3117e, V640_RENDER_COLOR = 0xff804020u,
	V640_RENDER_FENCE_AT = 0x1fc0,
};

struct v640_render_pages {
	uint64_t l3[512];
	uint32_t program[1024];
	uint32_t table[2048];
	uint32_t before[1024];
	uint32_t pixels[V640_RENDER_SIDE * V640_RENDER_SIDE];
	uint32_t after[1024];
};
_Static_assert(sizeof(struct v640_render_pages) == 10 * 4096 &&
    __builtin_offsetof(struct v640_render_pages, table) - 4096 == V640_RENDER_TABLE_IOVA - V640_RENDER_IOVA &&
    __builtin_offsetof(struct v640_render_pages, pixels) - 4096 == V640_RENDER_FB_IOVA - V640_RENDER_IOVA,
    "render page layout must agree with the host encoder");
_Static_assert(sizeof(v640_render_vs) <= V640_RENDER_FS_OFFSET &&
    sizeof(v640_render_fs) <= 4096 - V640_RENDER_FS_OFFSET &&
    sizeof(v640_render_table_prefix) <= V640_RENDER_FENCE_AT,
    "shaders, descriptor table and result occupy separate regions");

struct v640_render_result {
	uint32_t compared, wrong, guard_errors, first_bad_pixel, first_bad_value;
	uint32_t color_fence, cache_fence, fence, expected_fence, submitted, completed;
};

/* Build a fresh branch of the inactive CB0 tables before the usual attach
 * invalidates ASID 1. No prior or active translations at this directory slot. */
static bool
v640_native_render_prepare(struct v640_cp_memory *m, struct v640_render_pages *p)
{
	const unsigned index = V640_RENDER_IOVA >> 21;
	if (!m || !p || ((uintptr_t)p & 4095) || !m->root[0] || m->directory[index])
		return false;
	const uint64_t table_pa = kvtophys((vm_offset_t)p);
	if (!table_pa || (table_pa & 4095) || table_pa >= (1ull << 36))
		return false;
	memset(p, 0, sizeof(*p));
	for (size_t i = 0; i < (sizeof(*p) / 4096) - 1; ++i) {
		uint64_t pa = kvtophys((vm_offset_t)p + 4096 * (1 + i));
		if (!pa || (pa & 4095) || pa >= (1ull << 36))
			return false;
		p->l3[i] = pa | (i == 0 ? 0xec3u : 0xe43u);
	}
	memcpy(p->program, v640_render_vs, sizeof(v640_render_vs));
	memcpy((uint8_t *)p->program + V640_RENDER_FS_OFFSET, v640_render_fs, sizeof(v640_render_fs));
	memcpy(p->table, v640_render_table_prefix, sizeof(v640_render_table_prefix));
	for (size_t i = 0; i < V640_ARRAY_COUNT(p->before); ++i)
		p->before[i] = p->after[i] = V640_RENDER_GUARD;
	for (size_t i = 0; i < V640_ARRAY_COUNT(p->pixels); ++i)
		p->pixels[i] = V640_RENDER_CLEAR;
	hakios_cache_flush((uintptr_t)p, (uintptr_t)p + sizeof(*p));
	m->directory[index] = table_pa | 3;
	hakios_cache_clean((uintptr_t)m->directory, (uintptr_t)m->directory + sizeof(m->directory));
	return true;
}

static bool
v640_native_render(struct v640_smmu_report *r, struct v640_cp_memory *m,
    struct v640_render_pages *p, uint32_t cb, uint32_t gmucb, struct v640_render_result *result)
{
	if (!r || !m || !p || !result)
		return false;
	*result = (struct v640_render_result){ .first_bad_pixel = UINT32_MAX };
	const unsigned start = r->gpu_cp.completed, words = V640_ARRAY_COUNT(v640_render_pm4);
	if (r->gpu_cp.phase != 6 || start != r->gpu_cp.submitted ||
	    start >= V640_ARRAY_COUNT(m->ring) - words - 5 ||
	    !v640_cp_sample(r, cb, gmucb) || r->gpu_cp.rptr != start || r->gpu_cp.wptr != start)
		return false;
	volatile uint32_t *table = p->table;
	const uintptr_t table_va = (uintptr_t)p->table;
	hakios_cache_invalidate(table_va, table_va + sizeof(p->table));
	if (table[0] || table[1] || table[V640_RENDER_FENCE_AT / 4])
		return false;
	if (!v640_cp_submit(r, m, cb, gmucb, start, v640_render_pm4, words))
		return false;
	result->expected_fence = (uint32_t)now_us() | 0x80000000u;
	const uint32_t fence[] = { 0x70460004, 4, V640_RENDER_TABLE_IOVA + V640_RENDER_FENCE_AT,
	    0, result->expected_fence };
	result->submitted = start + words + V640_ARRAY_COUNT(fence);
	if (!v640_cp_submit(r, m, cb, gmucb, start + words, fence, V640_ARRAY_COUNT(fence)))
		return false;
	const uint64_t deadline = now_us() + 100000;
	for (;;) {
		hakios_cache_invalidate(table_va, table_va + 64);
		hakios_cache_invalidate(table_va + V640_RENDER_FENCE_AT, table_va + V640_RENDER_FENCE_AT + 64);
		result->color_fence = table[0];
		result->cache_fence = table[1];
		result->fence = table[V640_RENDER_FENCE_AT / 4];
		if (result->color_fence == 1 && result->cache_fence == 2 && result->fence == result->expected_fence)
			break;
		if (now_us() >= deadline)
			return false;
		v640_rx_delay(100);
	}
	hakios_cache_invalidate((uintptr_t)p->before, (uintptr_t)p->after + sizeof(p->after));
	const volatile uint32_t *pixels = p->pixels;
	for (size_t i = 0; i < V640_ARRAY_COUNT(p->pixels); ++i) {
		const uint32_t value = pixels[i];
		++result->compared;
		if (value != V640_RENDER_COLOR) {
			if (!result->wrong) {
				result->first_bad_pixel = (uint32_t)i;
				result->first_bad_value = value;
			}
			++result->wrong;
		}
	}
	const volatile uint32_t *before = p->before, *after = p->after;
	for (size_t i = 0; i < V640_ARRAY_COUNT(p->before); ++i) {
		result->guard_errors += before[i] != V640_RENDER_GUARD;
		result->guard_errors += after[i] != V640_RENDER_GUARD;
	}
	if (!v640_cp_sample(r, cb, gmucb) || r->gpu_cp.rptr != result->submitted ||
	    r->gpu_cp.wptr != result->submitted || (r->gpu_cp.status & ~1u))
		return false;
	result->completed = r->gpu_cp.completed;
	return result->completed == result->submitted && !result->wrong && !result->guard_errors;
}
#endif
