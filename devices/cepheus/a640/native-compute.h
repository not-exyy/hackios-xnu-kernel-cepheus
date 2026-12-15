/* SPDX-License-Identifier: MIT
 * FD640 fill_id smoke. Include after v640_cp_submit and before v640_cp_trial.
 * The generator uses the Metal plugin's PM4 encoder and the FD640 AIR fixture.
 */
#ifndef CEPHEUS_NATIVE_COMPUTE_H
#define CEPHEUS_NATIVE_COMPUTE_H
#include "native-compute-data.h"

enum {
	V640_COMPUTE_IOVA = 0x11000000, V640_COMPUTE_THREADS = 64,
	V640_COMPUTE_OUTPUT = 256 / 4, V640_COMPUTE_FENCE_BYTE = 0x180,
};
static const uint32_t v640_compute_c = 0xba5e4064u;

struct v640_compute_pages {
	uint64_t l3[512];
	uint32_t shader[1024], table[2048], io[1024];
};
_Static_assert(sizeof(struct v640_compute_pages) == 5 * 4096, "four GPU pages and one L3");
_Static_assert(__builtin_offsetof(struct v640_compute_pages, table) == 8192 &&
    __builtin_offsetof(struct v640_compute_pages, io) == 16384, "IOVAs used by compute::encode");
_Static_assert(V640_ARRAY_COUNT(v640_compute_dispatch) < 256, "bounded ring packet scratch");

struct v640_compute_result {
	uint32_t submitted, completed, compared, wrong, bad_guard, first_bad, observed;
	uint32_t rb_done, cache_done, fence, expected_fence;
};

static uint32_t
v640_compute_expected(unsigned i)
{
	if (i == 0) return v640_compute_c; /* UBO1 at page base; ir3 reads c4.x. */
	if (i >= V640_COMPUTE_OUTPUT && i < V640_COMPUTE_OUTPUT + V640_COMPUTE_THREADS)
		return (i - V640_COMPUTE_OUTPUT) * 0x9e3779b1u + v640_compute_c;
	return 0x5a3c960fu ^ (i * 0x01010101u);
}

static bool
v640_native_compute_prepare(struct v640_cp_memory *m, struct v640_compute_pages *p)
{
	const unsigned directory = V640_COMPUTE_IOVA >> 21;
	if (!m || !p || ((uintptr_t)p & 4095) || !m->root[0] || m->directory[directory]) return false;
	const uintptr_t begin = (uintptr_t)p;
	const uint64_t root = kvtophys(begin);
	if (!root || (root & 4095) || root > (1ull << 36) - sizeof(*p)) return false;
	/* v640_alloc_dma supplied physically contiguous pages and retained the VM allocation. */
	for (unsigned i = 1; i < 5; ++i)
		if (kvtophys(begin + i * 4096) != root + i * 4096) return false;
	memset(p, 0, sizeof(*p));
	for (unsigned i = 0; i < 4; ++i)
		p->l3[i] = (root + (i + 1) * 4096) | (i == 0 ? 0xec3 : 0xe43);
	memcpy(p->shader, v640_compute_shader, sizeof(v640_compute_shader));
	memcpy(p->table, v640_compute_table, sizeof(v640_compute_table));
	for (unsigned i = 0; i < V640_ARRAY_COUNT(p->io); ++i) {
		uint32_t word = v640_compute_expected(i);
		p->io[i] = i >= V640_COMPUTE_OUTPUT && i < V640_COMPUTE_OUTPUT + V640_COMPUTE_THREADS ? ~word : word;
	}
	hakios_cache_flush(begin, begin + sizeof(*p));
	m->directory[directory] = root | 3;
	hakios_cache_clean((uintptr_t)m->directory, (uintptr_t)m->directory + sizeof(m->directory));
	return true;
}

static bool
v640_native_compute(struct v640_smmu_report *r, struct v640_cp_memory *m, struct v640_compute_pages *p,
    uint32_t cb, uint32_t gmucb, struct v640_compute_result *result)
{
	if (!r || !m || !p || !result) return false;
	*result = (struct v640_compute_result){ .first_bad = UINT32_MAX };
	const unsigned start = r->gpu_cp.completed;
	const unsigned dispatch = V640_ARRAY_COUNT(v640_compute_dispatch);
	uint32_t packet[V640_ARRAY_COUNT(v640_compute_dispatch) + 5];
	if (r->gpu_cp.phase != 6 || !r->gpu_cp.expected_fence || r->gpu_cp.fence != r->gpu_cp.expected_fence ||
	    r->gpu_cp.marker != V640_CP_MARKER || start != r->gpu_cp.submitted ||
	    start >= V640_ARRAY_COUNT(m->ring) - V640_ARRAY_COUNT(packet))
		return false;
	volatile uint32_t *fence = m->scratch + V640_COMPUTE_FENCE_BYTE / 4;
	volatile uint32_t *ts = p->table + V640_COMPUTE_TIMESTAMP / 4;
	hakios_cache_invalidate((uintptr_t)fence, (uintptr_t)fence + 4);
	hakios_cache_invalidate((uintptr_t)ts, (uintptr_t)ts + 8);
	if (*fence || ts[0] || ts[1]) return false;
	memcpy(packet, v640_compute_dispatch, sizeof(v640_compute_dispatch));
	result->expected_fence = (r->gpu_cp.expected_fence & 0x3fffffffu) | 0x40000000u;
	packet[dispatch] = 0x70460004; /* CP_EVENT_WRITE CACHE_FLUSH_TS, immediate value. */
	packet[dispatch + 1] = 4;
	packet[dispatch + 2] = V640_CP_SCRATCH + V640_COMPUTE_FENCE_BYTE;
	packet[dispatch + 3] = 0;
	packet[dispatch + 4] = result->expected_fence;
	result->submitted = start + V640_ARRAY_COUNT(packet);
	if (!v640_cp_submit(r, m, cb, gmucb, start, packet, V640_ARRAY_COUNT(packet))) return false;
	result->completed = r->gpu_cp.completed;
	uint64_t deadline = now_us() + 100000;
	do {
		hakios_cache_invalidate((uintptr_t)fence, (uintptr_t)fence + 4);
		result->fence = *fence;
		if (result->fence) break;
		v640_rx_delay(100);
	} while (now_us() < deadline);
	hakios_cache_invalidate((uintptr_t)p->table, (uintptr_t)p->io + sizeof(p->io));
	result->rb_done = ts[0];
	result->cache_done = ts[1];
	const volatile uint32_t *io = p->io;
	for (unsigned i = 0; i < V640_ARRAY_COUNT(p->io); ++i) {
		const bool output = i >= V640_COMPUTE_OUTPUT && i < V640_COMPUTE_OUTPUT + V640_COMPUTE_THREADS;
		result->compared += output;
		uint32_t actual = io[i];
		if (actual != v640_compute_expected(i)) {
			if (output) ++result->wrong;
			else ++result->bad_guard;
			if (result->first_bad == UINT32_MAX) {
				result->first_bad = i;
				result->observed = actual;
			}
		}
	}
	return result->fence == result->expected_fence && result->rb_done == 1 && result->cache_done == 2 &&
	    result->completed == result->submitted && !result->wrong && !result->bad_guard &&
	    v640_cp_sample(r, cb, gmucb) && r->gpu_cp.rptr == result->completed &&
	    r->gpu_cp.wptr == result->completed && !(r->gpu_cp.status & ~1u);
}
#endif
