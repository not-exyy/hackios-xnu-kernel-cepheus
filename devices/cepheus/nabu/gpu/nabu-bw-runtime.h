/* SPDX-License-Identifier: APSL-2.0
 * Finite Mi 9 frequency validation. The owner has checked the exact PERF
 * and BCM tables. Use only its authenticated GMU and its idle graphics ring.
 */
static bool
v640_bw_end_read(unsigned row, uint32_t *hz, int32_t *hot)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	int32_t before, after;
	if (row < 1 || row > 5 || v640_dcvs.level != row || !v640_dcvs_check(&before))
		return false;
	*hz = v640_measure(&io, 0x0b);
	if (!v640_dcvs_check(&after))
		return false;
	/* Retain the hottest of the policy sample and both readback samples. */
	if (*hot < before)
		*hot = before;
	if (*hot < after)
		*hot = after;
	return *hz >= v640_bw_hz[row] - 10000000u &&
	    *hz <= v640_bw_hz[row] + 10000000u;
}

/* Probe the active rows on pinned offscreen targets before userspace.
 * Keep the interconnect vote paired with GX on the way back down too. */
static bool
v640_bw_load(struct v640_smmu_report *r, uint32_t gmucb)
{
	static const unsigned path[] = {2, 3, 4, 5, 4, 3, 2, 1};
	if (!v640_bw_accepted || !v640_blit_verified || v640_dcvs.seq != 8 ||
	    v640_dcvs.level != 1 || v640_dcvs.ready)
		return false;
	for (unsigned i = 0; i < sizeof(path) / sizeof(*path); ++i) {
		const unsigned row = path[i];
		const uint32_t rp = v640_rx_read(V640_CP_RPTR), wp = v640_rx_read(V640_CP_WPTR);
		if (v640_io_failed || rp != wp || rp != r->gpu_cp.completed || rp >= 8192 ||
		    !v640_dcvs_vote(row, false))
			return false;
		if (i >= 1 && i <= 3) {
			uint32_t hz = 0;
			int32_t hot = -1;
			if (!v640_bw_blits(r, gmucb, row) || !v640_bw_end_read(row, &hz, &hot) || hot >= 550)
				return false;
			printf("nabu-bw: blit seq=%u row=%u final_hz=%u hot=%d\n", v640_dcvs.seq, row, hz, hot);
		}
	}
	return v640_dcvs.seq == 16 && v640_dcvs.level == 1;
}

/* Collect real compositor work between two measurements of the same row.
 * Under gGPULock, after gpu_times() and only with all fences complete.
 * Avoid an elevated idle floor on a static screen. A busy client defers
 * changes until the fence and both ring pointers agree. */
static bool
v640_bw_tick(uint64_t now)
{
	static uint32_t first_fence, attempts;
	static bool descending;
	const unsigned row = v640_dcvs.level;
	const uint64_t elapsed = now - v640_dcvs.window;
	int32_t hot = -1;
	if (row < 1 || row > 5 || !v640_bw_accepted || !v640_dcvs.ready)
		goto fail;
	if (row == 1) {
		if (v640_dcvs.peak <= 86400 || elapsed > 1000000) {
			if (elapsed >= 100000) {
				v640_dcvs.busy = v640_dcvs.peak = 0;
				v640_dcvs.window = now;
			}
			return true;
		}
	} else if (!descending && elapsed < 125000) {
		return true;
	}
	if (!v640_dcvs_check(&hot))
		goto fail;
	const uint32_t rp = v640_rx_read(V640_CP_RPTR), wp = v640_rx_read(V640_CP_WPTR);
	if (v640_io_failed || rp >= 8192 || wp >= 8192)
		goto fail;
	if (rp != wp)
		return true;
	if (row == 1) {
		if (hot >= 580) {
			v640_dcvs.window = now;
			v640_dcvs.busy = v640_dcvs.peak = 0;
			return true;
		}
		++attempts;
	} else if (!descending) {
		const uint32_t count = gpu_timed - first_fence;
		const bool work = count && v640_dcvs.busy && v640_dcvs.peak &&
		    v640_dcvs.busy >= v640_dcvs.peak && v640_dcvs.busy <= 19200000;
		if (!work && elapsed < 450000 && hot < 580)
			return true;
		uint32_t hz = 0;
		if (!v640_bw_end_read(row, &hz, &hot))
			goto fail;
		printf("nabu-bw: ca seq=%u row=%u start=%u end=%u ticks=%llu peak=%llu elapsed_us=%llu "
		    "rptr=%u wptr=%u final_hz=%u hot=%d\n", v640_dcvs.seq, row, first_fence, gpu_timed,
		    v640_dcvs.busy, v640_dcvs.peak, elapsed, rp, wp, hz, hot);
		if (row == 5 || !work || hot >= 580 || elapsed > 1000000) {
			descending = true;
			if (row == 5 && work)
				v640_dcvs.loaded = true;
		}
	}
	/* Continue down through adjacent rows, checking each ACK and actual GX. */
	const uint32_t next = descending ? row - 1 : row + 1;
	if (!v640_dcvs_vote(next, true))
		goto fail;
	bzero(&a640_cp_load, sizeof(a640_cp_load));
	__atomic_store_n(&core_khz, v640_bw_hz[next] / 1000, __ATOMIC_RELEASE);
	first_fence = gpu_timed;
	v640_dcvs.busy = v640_dcvs.peak = 0;
	v640_dcvs.window = now_us();
	if (next == 1) {
		descending = false;
		if (v640_dcvs.loaded || attempts >= 3) {
			v640_dcvs.ready = false;
			printf("nabu-bw: returned row=1 index=3 attempts=%u loaded=%u\n",
			    attempts, (unsigned)v640_dcvs.loaded);
			return false;
		}
	}
	return true;
fail:
	v640_dcvs.failed = true;
	__atomic_store_n(&a640_native_runtime_faulted, true, __ATOMIC_RELEASE);
	darwin_loader_request_stop();
	printf("nabu-bw: aborted, requesting cold reset\n");
	return false;
}

