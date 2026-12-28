/* SPDX-License-Identifier: APSL-2.0
 * Timed offscreen fills after the cold CP and BLIT checks, before adoption.
 * The caller holds RX2, selects one stock GX row and brackets us with GCC
 * measurements. This uses the existing 4 KiB target, not a DDR rate counter.
 */
#ifndef CEPHEUS_NABU_BLIT_LOAD_H
#define CEPHEUS_NABU_BLIT_LOAD_H

static bool
v640_bw_blits(struct v640_smmu_report *r, uint32_t gmucb, unsigned level)
{
	enum { batches = 8, words = 120, first = 132, time_at = 0x400 };
	struct v640_cp_memory *m = (void *)v640_cp_dma.va;
	struct v640_blit_pages *p = (void *)v640_blit_dma.va;
	uint32_t packet[words], marker = 0;
	uint64_t ticks = 0;
	int32_t hot = -1;

	_Static_assert(V640_ARRAY_COUNT(v640_blit_commands) == words - 8, "expected cold blit stream");
	_Static_assert(sizeof(p->pixels) == 4096, "expected one page of pixels");
	_Static_assert(first + 3 * batches * words < V640_ARRAY_COUNT(m->ring), "no ring wrap");
	_Static_assert(time_at + 16 <= sizeof(m->scratch), "timestamp bounds");
	if (!v640_native_bw || v640_native_mode != 7 || !v640_blit_verified ||
	    !m || !p || !r || r != v640_dcvs.report || gmucb != v640_dcvs.cb ||
	    level < 3 || level > 5 || v640_dcvs.level != level || v640_dcvs.ready ||
	    r->gpu_cp.phase != 6 || !r->gpu_cp.expected_fence ||
	    r->gpu_cp.fence != r->gpu_cp.expected_fence || r->gpu_cp.marker != V640_CP_MARKER ||
	    r->gpu_cp.completed != first + (level - 3) * batches * words)
		return false;

	const uint32_t cb = V640_KGSL_SMMU + r->cb_base;
	const uintptr_t frame = (uintptr_t)p->pixels;
	const uintptr_t scratch = (uintptr_t)m->scratch;
	volatile uint32_t *s = m->scratch;
	const unsigned color = V640_BLIT_COLOR_AT / 4, cache = V640_BLIT_CACHE_AT / 4;
	const unsigned mark = V640_BLIT_MARKER_AT / 4, t = time_at / 4;

	/* ring_time() uses CP_REG_TO_MEM (type 7, opcode 0x3e, three words)
	 * to copy the 64-bit 19.2 MHz CP_ALWAYS_ON_COUNTER. Leave the final
	 * WFI after both flushes and put the second stamp before CP_MEM_WRITE. */
	packet[0] = packet[112] = 0x703e8003u;
	packet[1] = packet[113] = 0x0980u | (2u << 18) | (1u << 30);
	packet[2] = V640_CP_SCRATCH + time_at;
	packet[114] = packet[2] + 8;
	packet[3] = packet[115] = 0;
	memcpy(packet + 4, v640_blit_commands, 108 * sizeof(uint32_t));
	memcpy(packet + 116, v640_blit_commands + 108, 4 * sizeof(uint32_t));
	if (packet[105] != V640_BLIT_COLOR_DONE || packet[110] != V640_BLIT_CACHE_DONE ||
	    packet[119] != V640_BLIT_MARKER)
		return false;

	for (unsigned i = 0; i < batches; ++i) {
		const uint32_t tag = (level << 8) | (i + 1);
		const unsigned start = r->gpu_cp.completed;
		if (start != r->gpu_cp.submitted || start >= V640_ARRAY_COUNT(m->ring) - words ||
		    !v640_dcvs_check(&hot) || hot < 0 || hot >= 550 ||
		    !v640_cp_sample(r, cb, gmucb) || r->gpu_cp.rptr != start ||
		    r->gpu_cp.wptr != start || (r->gpu_cp.status & ~1u))
			return false;
		packet[105] = V640_BLIT_COLOR_DONE ^ tag;
		packet[110] = V640_BLIT_CACHE_DONE ^ tag;
		packet[119] = marker = 0x424c0000u | tag;
		s[color] = s[cache] = s[mark] = 0;
		s[t] = s[t + 1] = s[t + 2] = s[t + 3] = 0;
		darwin_cache_flush(scratch + V640_BLIT_COLOR_AT, scratch + time_at + 64);
		for (unsigned y = 0; y < V640_BLIT_HEIGHT; ++y)
			for (unsigned x = 0; x < V640_BLIT_WIDTH; ++x)
				p->pixels[y][x] = V640_BLIT_CANARY ^ tag;
		darwin_cache_flush(frame, frame + sizeof(p->pixels));
		if (!v640_cp_submit(r, m, cb, gmucb, start, packet, words) ||
		    r->gpu_cp.submitted != start + words || r->gpu_cp.completed != start + words)
			return false;
		const uint64_t deadline = now_us() + 100000;
		for (;;) {
			darwin_cache_invalidate(scratch + V640_BLIT_COLOR_AT, scratch + time_at + 64);
			if (s[color] == packet[105] && s[cache] == packet[110] && s[mark] == marker)
				break;
			if (now_us() >= deadline)
				return false;
			v640_rx_delay(100);
		}
		const uint64_t begin = s[t] | ((uint64_t)s[t + 1] << 32);
		const uint64_t end = s[t + 2] | ((uint64_t)s[t + 3] << 32);
		if (!begin || end <= begin || end - begin > 1920000 ||
		    !v640_cp_sample(r, cb, gmucb) || r->gpu_cp.rptr != start + words ||
		    r->gpu_cp.wptr != start + words || (r->gpu_cp.status & ~1u))
			return false;
		ticks += end - begin;
		darwin_cache_invalidate(frame, frame + sizeof(p->pixels));
		for (unsigned y = 0; y < V640_BLIT_HEIGHT; ++y) {
			const uint32_t expected = y < 5 ? 0xffff8000u : y < 11 ? 0xffffffffu : 0xff0080ffu;
			for (unsigned x = 0; x < V640_BLIT_WIDTH; ++x)
				if (((volatile uint32_t *)p->pixels[y])[x] != expected)
					return false;
		}
	}
	if (!v640_dcvs_check(&hot) || hot < 0 || hot >= 550)
		return false;
	printf("nabu-blit: row=%u batches=8 pixels=8192 wrong=0 ticks=%llu rptr=%u wptr=%u marker=%#x\n",
	    level, (unsigned long long)ticks, r->gpu_cp.rptr, r->gpu_cp.wptr, marker);
	return true;
}
#endif
