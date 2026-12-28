/* SPDX-License-Identifier: APSL-2.0
 * Isolated RX2 runtime, under gGPULock, before any client submits work.
 * The caller checks the power lease, stop flag and TSENS before each batch.
 * A failure is terminal: retain the DMA pages and request cold reset.
 */
#ifndef CEPHEUS_NABU_SOAK_H
#define CEPHEUS_NABU_SOAK_H

#define V640_SOAK_REPS 256u

static void
v640_soak_stamp(uint32_t offset)
{
	ring_command(CP_REG_TO_MEM, 3);
	ring(CP_ALWAYS_ON_COUNTER | (2u << 18) | (1u << 30));
	ring(V640_CP_SCRATCH + offset);
	ring(0);
}

static bool
v640_soak_batch(uint32_t *ticks)
{
	/* All ring packets are four words. The existing ring_send() cleans
	 * both spans on wrap. Keep a gap and never straddle the ring end. */
	enum { stamp_at = 0x200, done_at = 0x240, ib_at = 0x800,
	       ib_words = V640_ARRAY_COUNT(v640_blit_commands),
	       words = 4 * (V640_SOAK_REPS + 3), timeout_us = 20000 };
	static uint32_t serial;
	struct v640_cp_memory *m = (void *)v640_cp_dma.va;
	struct v640_blit_pages *p = (void *)v640_blit_dma.va;
	struct v640_smmu_report *r = v640_dcvs.report;
	_Static_assert(RING_WORDS == 8192 && RING_WORDS == V640_ARRAY_COUNT(m->ring) &&
	    words < RING_WORDS, "one bounded batch in an idle ring");
	_Static_assert(V640_CP_SCRATCH == CORE_SCRATCH_ADDRESS && V640_CP_RING == CORE_RING_ADDRESS,
	    "native and adopted ring mappings must agree");
	_Static_assert(GPU_FENCE_AT + 64 <= V640_BLIT_COLOR_AT && V640_BLIT_MARKER_AT + 64 <= stamp_at &&
	    stamp_at + 16 <= done_at && done_at + 64 <= GPU_TIMES_AT &&
	    GPU_TIMES_AT + 16 * GPU_TIMES <= ib_at, "private scratch slots");
	_Static_assert(ib_words == 112 && ib_at + sizeof(v640_blit_commands) <= sizeof(m->scratch),
	    "the stock blit must fit in the unused half of scratch");
	_Static_assert(sizeof(p->pixels) == 4096, "one pinned offscreen page");
	if (!ticks)
		return false;
	*ticks = 0;
	if (!m || !p || !r || !v640_blit_verified || !v640_native_bw || !v640_bw_accepted ||
	    v640_native_mode != 7 || !gpu_kept || !a640_native_runtime_active || gpu_fence || gpu_timed ||
	    __atomic_load_n(&a640_native_runtime_faulted, __ATOMIC_ACQUIRE) || v640_io_failed ||
	    core_ring.memory != (uintptr_t)m->ring || core_scratch.memory != (uintptr_t)m->scratch ||
	    ring_at >= RING_WORDS || (ring_at & 3) || ring_at != ring_sent)
		return false;
	const uint32_t cb = V640_KGSL_SMMU + r->cb_base, gmucb = v640_dcvs.cb;
	const uint32_t target = (ring_at + words) % RING_WORDS;
	if (!v640_cp_sample(r, cb, gmucb) || v640_io_failed || r->gpu_cp.cp_irq ||
	    r->gpu_cp.rptr != ring_at || r->gpu_cp.wptr != ring_at || (r->gpu_cp.status & ~1u))
		return false;

	/* The blit IB is immutable while submitted. Its existing color/cache
	 * flushes and WAIT_FOR_IDLE precede its marker. Re-arm all witnesses
	 * before publication so a stale frame cannot satisfy this batch. */
	const uintptr_t scratch = (uintptr_t)m->scratch, frame = (uintptr_t)p->pixels;
	const unsigned t = stamp_at / 4, done = done_at / 4;
	volatile uint32_t *s = m->scratch;
	const uint32_t tag = ++serial;
	if (!tag)
		return false;
	s[V640_BLIT_COLOR_AT / 4] = s[V640_BLIT_CACHE_AT / 4] = s[V640_BLIT_MARKER_AT / 4] = 0;
	s[t] = s[t + 1] = s[t + 2] = s[t + 3] = s[done] = 0;
	memcpy(m->scratch + ib_at / 4, v640_blit_commands, sizeof(v640_blit_commands));
	darwin_cache_flush(scratch + V640_BLIT_COLOR_AT, scratch + done_at + 64);
	darwin_cache_flush(scratch + ib_at, scratch + ib_at + sizeof(v640_blit_commands));
	for (unsigned y = 0; y < V640_BLIT_HEIGHT; ++y)
		for (unsigned x = 0; x < V640_BLIT_WIDTH; ++x)
			p->pixels[y][x] = V640_BLIT_CANARY;
	darwin_cache_flush(frame, frame + sizeof(p->pixels));
	v640_soak_stamp(stamp_at);
	for (unsigned i = 0; i < V640_SOAK_REPS; ++i) {
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring(V640_CP_SCRATCH + ib_at);
		ring(0);
		ring(ib_words);
	}
	v640_soak_stamp(stamp_at + 8);
	ring_command(CP_MEM_WRITE, 3);
	ring(V640_CP_SCRATCH + done_at);
	ring(0);
	ring(tag);
	if (ring_at != target)
		return false;
	const uint64_t deadline = now_us() + timeout_us;
	ring_send();
	if (ring_sent != target)
		return false;
	for (;;) {
		if (v640_io_failed || now_us() >= deadline)
			return false;
		darwin_cache_invalidate(scratch + done_at, scratch + done_at + 64);
		if (s[done] == tag) {
			/* cp_sample checks CP fault/protect, RBBM error interrupts,
			 * both SMMU contexts, global faults, GX power and GMU state. */
			if (!v640_cp_sample(r, cb, gmucb) || v640_io_failed || r->gpu_cp.cp_irq ||
			    r->gpu_cp.wptr != target)
				return false;
			if (r->gpu_cp.rptr == target && !(r->gpu_cp.status & ~1u))
				break;
		}
		v640_rx_delay(10);
	}
	darwin_cache_invalidate(scratch + V640_BLIT_COLOR_AT, scratch + done_at + 64);
	if (s[done] != tag || s[V640_BLIT_COLOR_AT / 4] != V640_BLIT_COLOR_DONE ||
	    s[V640_BLIT_CACHE_AT / 4] != V640_BLIT_CACHE_DONE || s[V640_BLIT_MARKER_AT / 4] != V640_BLIT_MARKER)
		return false;
	const uint64_t begin = s[t] | ((uint64_t)s[t + 1] << 32);
	const uint64_t end = s[t + 2] | ((uint64_t)s[t + 3] << 32);
	if (!begin || end <= begin || end - begin > timeout_us * 192u / 10u)
		return false;
	darwin_cache_invalidate(frame, frame + sizeof(p->pixels));
	for (unsigned y = 0; y < V640_BLIT_HEIGHT; ++y) {
		const uint32_t expected = y < 5 ? 0xffff8000u : y < 11 ? 0xffffffffu : 0xff0080ffu;
		for (unsigned x = 0; x < V640_BLIT_WIDTH; ++x)
			if (((volatile uint32_t *)p->pixels[y])[x] != expected)
				return false;
	}
	*ticks = (uint32_t)(end - begin);
	return true;
}
#endif
