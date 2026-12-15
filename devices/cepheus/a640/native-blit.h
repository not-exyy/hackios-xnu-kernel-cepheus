/* SPDX-License-Identifier: APSL-2.0
 * Offscreen version of HakiOS 16.5 drivers/gpu/hakios.adreno.c step_frame
 * and ring_fill (Mi 9). The extra CP_MEM_WRITE follows the donor's final WFI.
 * Include after v640_cp_submit in the native XNU sequence.
 */
#ifndef CEPHEUS_A640_NATIVE_BLIT_H
#define CEPHEUS_A640_NATIVE_BLIT_H

enum {
	V640_BLIT_IOVA = 0x10000000, V640_BLIT_WIDTH = 64, V640_BLIT_HEIGHT = 16,
	V640_BLIT_PITCH = V640_BLIT_WIDTH * 4,
	V640_BLIT_COLOR_AT = 0xc0, V640_BLIT_CACHE_AT = 0x100, V640_BLIT_MARKER_AT = 0x140,
	V640_BLIT_COLOR_DONE = 0x0c0c0c0c, V640_BLIT_CACHE_DONE = 0x0d0e0d0e,
	V640_BLIT_MARKER = 0x424c4954, V640_BLIT_CANARY = 0x5aa55aa5,
};

/* Give this its own page-aligned native allocation, pinned through cold reset. */
struct v640_blit_pages {
	uint64_t l3[512];
	uint32_t pixels[V640_BLIT_HEIGHT][V640_BLIT_WIDTH];
};
_Static_assert(__builtin_offsetof(struct v640_blit_pages, pixels) == 4096 &&
    sizeof(struct v640_blit_pages) == 8192, "one L3 table and one framebuffer page");

struct v640_blit_result {
	uint32_t color_fence, cache_fence, marker;
	uint32_t compared, wrong, first_bad_pixel, first_bad_value;
};

/* Call ONCE after the CP tables have been populated and before CB0 attach.
 * The existing root[0] covers this IOVA. CB0's normal attach invalidates its
 * ASID before enabling the stream. The caller owns all three table levels.
 */
static bool
v640_native_blit_prepare(struct v640_cp_memory *m, struct v640_blit_pages *p)
{
	const unsigned index = V640_BLIT_IOVA >> 21;
	if (!m || !p || ((uintptr_t)p & 4095) || !m->root[0] || m->directory[index])
		return false;
	const uint64_t table = kvtophys((vm_offset_t)p->l3);
	const uint64_t frame = kvtophys((vm_offset_t)p->pixels);
	if (!table || !frame || table == frame || ((table | frame) & 4095) ||
	    (table | frame) >= (1ull << 36))
		return false;
	memset(p->l3, 0, sizeof(p->l3));
	p->l3[0] = frame | 0xe43; /* Same nonsecure RW attributes as graphics scratch. */
	hakios_cache_clean((uintptr_t)p->l3, (uintptr_t)p->l3 + sizeof(p->l3));
	m->directory[index] = table | 3;
	hakios_cache_clean((uintptr_t)m->directory, (uintptr_t)m->directory + sizeof(m->directory));
	return true;
}

/* Register numbers and the individually emitted type-4 writes follow step 22. */
#define V640_BLIT_PARITY(v) ((1u ^ (unsigned)__builtin_parity(v)))
#define V640_BLIT_REG(r, v) (0x40000001u | (r) << 8 | V640_BLIT_PARITY(r) << 27), (v)
#define V640_BLIT_CMD(op, n) (0x70000000u | (op) << 16 | V640_BLIT_PARITY(op) << 23 | \
	V640_BLIT_PARITY(n) << 15 | (n))
#define V640_BLIT_BAND(top, bottom, red, green, blue) \
	V640_BLIT_REG(0x8405u, (top) << 16), \
	V640_BLIT_REG(0x8406u, ((bottom) << 16) | (V640_BLIT_WIDTH - 1)), \
	V640_BLIT_REG(0x8c2cu, (red)), V640_BLIT_REG(0x8c2du, (green)), \
	V640_BLIT_REG(0x8c2eu, (blue)), V640_BLIT_REG(0x8c2fu, 255), \
	V640_BLIT_REG(0x8c00u, 0x10f03080), V640_BLIT_REG(0x8400u, 0x10f03080), \
	V640_BLIT_REG(0xacc0u, 0xf181), V640_BLIT_REG(0x8c01u, 0), \
	V640_BLIT_REG(0x8c17u, 0x430), V640_BLIT_REG(0x8c18u, V640_BLIT_IOVA), \
	V640_BLIT_REG(0x8c19u, 0), V640_BLIT_REG(0x8c1au, V640_BLIT_PITCH >> 6), \
	V640_BLIT_CMD(0x26u, 0), V640_BLIT_CMD(0x2cu, 1), 3

static const uint32_t v640_blit_commands[] = {
	V640_BLIT_CMD(0x65u, 1), 12, /* RM6_BLIT2DSCALE */
	V640_BLIT_REG(0x8e07u, 0x10000000), /* cepheus RB_CCU_CNTL, sysmem */
	V640_BLIT_BAND(0, 4, 255, 128, 0),
	V640_BLIT_BAND(5, 10, 255, 255, 255),
	V640_BLIT_BAND(11, 15, 0, 128, 255),
	V640_BLIT_CMD(0x46u, 4), 0x1d, V640_CP_SCRATCH + V640_BLIT_COLOR_AT, 0, V640_BLIT_COLOR_DONE,
	V640_BLIT_CMD(0x46u, 4), 0x04, V640_CP_SCRATCH + V640_BLIT_CACHE_AT, 0, V640_BLIT_CACHE_DONE,
	V640_BLIT_CMD(0x26u, 0),
	V640_BLIT_CMD(0x3du, 3), V640_CP_SCRATCH + V640_BLIT_MARKER_AT, 0, V640_BLIT_MARKER,
};
_Static_assert(V640_ARRAY_COUNT(v640_blit_commands) == 108 + 4, "step 22 and completion marker");
#undef V640_BLIT_BAND
#undef V640_BLIT_CMD
#undef V640_BLIT_REG
#undef V640_BLIT_PARITY

/* Called on the same lease and idle graphics queue immediately after CP PASS.
 * The zero scratch words are cold-start preconditions in this one-shot trial.
 */
static bool
v640_native_blit(struct v640_smmu_report *r, struct v640_cp_memory *m, struct v640_blit_pages *p,
    uint32_t cb, uint32_t gmucb, struct v640_blit_result *result)
{
	if (!r || !m || !p || !result)
		return false;
	*result = (struct v640_blit_result){ .first_bad_pixel = UINT32_MAX };
	const unsigned start = r->gpu_cp.completed, count = V640_ARRAY_COUNT(v640_blit_commands);
	if (r->gpu_cp.phase != 6 || !r->gpu_cp.expected_fence || r->gpu_cp.fence != r->gpu_cp.expected_fence ||
	    r->gpu_cp.marker != V640_CP_MARKER || start != r->gpu_cp.submitted ||
	    start >= V640_ARRAY_COUNT(m->ring) - count ||
	    !v640_cp_sample(r, cb, gmucb) || r->gpu_cp.rptr != start || r->gpu_cp.wptr != start ||
	    (r->gpu_cp.status & ~1u))
		return false;
	volatile uint32_t *scratch = m->scratch;
	const uintptr_t scratch_start = (uintptr_t)m->scratch + V640_BLIT_COLOR_AT;
	const uintptr_t scratch_end = (uintptr_t)m->scratch + V640_BLIT_MARKER_AT + 64;
	hakios_cache_invalidate(scratch_start, scratch_end);
	if (scratch[V640_BLIT_COLOR_AT / 4] || scratch[V640_BLIT_CACHE_AT / 4] || scratch[V640_BLIT_MARKER_AT / 4])
		return false;
	const uintptr_t frame = (uintptr_t)p->pixels;
	for (unsigned y = 0; y < V640_BLIT_HEIGHT; ++y)
		for (unsigned x = 0; x < V640_BLIT_WIDTH; ++x)
			p->pixels[y][x] = V640_BLIT_CANARY;
	hakios_cache_flush(frame, frame + sizeof(p->pixels));
	if (!v640_cp_submit(r, m, cb, gmucb, start, v640_blit_commands, count))
		return false;
	const uint64_t deadline = now_us() + 100000;
	for (;;) {
		hakios_cache_invalidate(scratch_start, scratch_end);
		result->color_fence = scratch[V640_BLIT_COLOR_AT / 4];
		result->cache_fence = scratch[V640_BLIT_CACHE_AT / 4];
		result->marker = scratch[V640_BLIT_MARKER_AT / 4];
		if (result->color_fence == V640_BLIT_COLOR_DONE && result->cache_fence == V640_BLIT_CACHE_DONE &&
		    result->marker == V640_BLIT_MARKER)
			break;
		if (now_us() >= deadline)
			return false;
		v640_rx_delay(100);
	}
	hakios_cache_invalidate(frame, frame + sizeof(p->pixels));
	for (unsigned y = 0; y < V640_BLIT_HEIGHT; ++y) {
		const uint32_t expected = y < 5 ? 0xffff8000u : y < 11 ? 0xffffffffu : 0xff0080ffu;
		for (unsigned x = 0; x < V640_BLIT_WIDTH; ++x) {
			const uint32_t value = ((volatile uint32_t *)p->pixels[y])[x];
			++result->compared;
			if (value != expected && result->wrong++ == 0) {
				result->first_bad_pixel = y * V640_BLIT_WIDTH + x;
				result->first_bad_value = value;
			}
		}
	}
	return v640_cp_sample(r, cb, gmucb) && r->gpu_cp.rptr == start + count &&
	    r->gpu_cp.wptr == start + count && !(r->gpu_cp.status & ~1u) && result->wrong == 0;
}
#endif
