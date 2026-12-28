/* SPDX-License-Identifier: APSL-2.0
 * Mi 9, single bounded RX2 session. Never send a vote across an active fence.
 * The short pre-client batches and the ordinary compositor never share an IB.
 */
extern uint32_t darwin_bench_down;

enum v640_phase {
	V640_LOW, V640_RAMP, V640_STRESS, V640_RETURN, V640_UI,
	V640_TEST, V640_FALL, V640_WAIT, V640_DRAG, V640_COOL, V640_DONE, V640_QUIET
};
static struct {
	enum v640_phase phase;
	uint64_t began, tick, ticks, measured;
	uint32_t batches, last, gestures, stage, bins[4];
	int32_t max_hot;
} v640_trial;

static bool
v640_bench_step(uint32_t row, uint64_t event)
{
	const uint32_t prev = v640_dcvs.level;
	if ((row > prev && v640_dcvs.seq + row > 40) || !v640_dcvs_vote(row, true))
		return false;
	if (prev == 1) {
		uint64_t limit = v640_trial.phase == V640_RAMP ? (v640_bench_long ? 184000000 : 49000000) :
		    v640_trial.phase == V640_TEST ? 24000000 : 4000000;
		v640_bench_deadline = now_us() + limit;
	} else if (row == 1) {
		v640_bench_deadline = 0;
	}
	bzero(&a640_cp_load, sizeof(a640_cp_load));
	__atomic_store_n(&core_khz, v640_bw_hz[row] / 1000, __ATOMIC_RELEASE);
	printf("nabu-rate: phase=%u seq=%u row=%u at=%llu event=%llu fence=%u\n",
	    (unsigned)v640_trial.phase, v640_dcvs.seq, row, now_us(), event, gpu_timed);
	v640_dcvs.busy = v640_dcvs.peak = 0;
	v640_dcvs.window = now_us();
	return true;
}

static bool
v640_bench_sample(int32_t *hot)
{
	const uint32_t row = v640_dcvs.level;
	uint32_t hz = 0;
	if (!v640_bw_end_read(row, &hz, hot))
		return false;
	if (*hot > v640_trial.max_hot)
		v640_trial.max_hot = *hot;
	uint64_t at = now_us();
	printf("nabu-sample: phase=%u row=%u at=%llu hz=%u hot=%d fence=%u\n",
	    (unsigned)v640_trial.phase, row, at, hz, *hot, gpu_timed);
	v640_trial.measured = at;
	return true;
}

static void
v640_bench_begin(uint64_t now)
{
	v640_trial.tick = v640_trial.began = now;
	v640_trial.batches = 0;
	v640_trial.ticks = 0;
	v640_trial.max_hot = 0;
}

/* Pace batches outside the GPU lock. Escalate immediately on a hot
 * reading and require 1.5 C of hysteresis before resuming faster service.
 * Frequency, memory vote and power corners stay unchanged. */
static uint32_t
v640_bench_pace(int32_t hot)
{
	static const int32_t threshold[] = {520, 540, 560};
	static const uint32_t pause[] = {1, 2, 4, 10};
	static const uint32_t burst[] = {8000, 4000, 2000, 1};
	unsigned stage = v640_trial.stage;
	while (stage < 3 && hot >= threshold[stage])
		stage++;
	while (stage && hot < threshold[stage - 1] - 15)
		stage--;
	v640_trial.stage = stage;
	v640_bench_pause = pause[stage];
	return burst[stage];
}

/* Return to the worker at least every few milliseconds, allowing the ordinary
 * GPU client to interrupt the soak. Only before the first client fence. */
static bool
v640_bench_load(uint64_t now, int32_t hot)
{
	const uint32_t row = v640_dcvs.level;
	const bool paced = row == 5 && v640_bench_long;
	const uint64_t limit = row == 1 ? 2000000 : paced ? 180000000 : 45000000;
	if (hot > v640_trial.max_hot)
		v640_trial.max_hot = hot;
	if (!v640_trial.began) {
		if (hot >= 580) {
			v640_trial.phase = V640_RETURN;
			return true;
		}
		if (!v640_bench_sample(&hot))
			return false;
		v640_bench_begin(now_us());
		v640_trial.max_hot = hot;
	}
	const uint64_t deadline = v640_trial.began + limit;
	uint64_t at = now_us();
	uint32_t burst = paced ? v640_bench_pace(hot) : 8000;
	do {
		if (gpu_fence || hot >= 580 || at >= deadline)
			break;
		uint32_t ticks = 0;
		if (!v640_soak_batch(&ticks) || !v640_dcvs_check(&hot))
			return false;
		if (paced) {
			v640_trial.bins[v640_trial.stage]++;
			burst = v640_bench_pace(hot);
		}
		v640_trial.batches++;
		v640_trial.ticks += ticks;
		if (hot > v640_trial.max_hot)
			v640_trial.max_hot = hot;
		at = now_us();
	} while (at - now < burst);
	bool end = gpu_fence || hot >= 580 || at >= deadline;
	if (end || at - v640_trial.tick >= 5000000) {
		if (!v640_bench_sample(&hot))
			return false;
		end = end || hot >= 580;
		if (paced)
			printf("nabu-pace: us=%llu stage=%u hot=%d bins=%u,%u,%u,%u\n",
			    at - v640_trial.began, v640_trial.stage, hot, v640_trial.bins[0],
			    v640_trial.bins[1], v640_trial.bins[2], v640_trial.bins[3]);
		printf("nabu-soak: row=%u us=%llu batches=%u reps=%u ticks=%llu hot=%d ptr=%u done=%u reason=%u\n",
		    row, at - v640_trial.began, v640_trial.batches, V640_SOAK_REPS, v640_trial.ticks,
		    v640_trial.max_hot, ring_at, (unsigned)end, gpu_fence ? 2u : hot >= 580 ? 1u : 0u);
		v640_trial.tick = at;
	}
	if (end) {
		v640_trial.began = 0;
		v640_trial.phase = row == 1 && !gpu_fence && hot < 580 ? V640_RAMP : V640_RETURN;
	}
	return true;
}

/* Display-only cue. A single release store publishes the timestamp (us),
 * phase and TSENS sample together. This does not grant a GPU vote. */
extern uint64_t darwin_bench_cue;
static void
v640_publish_cue(uint64_t now, int32_t hot, bool available)
{
	static uint64_t cool_since, last;
	static bool ready;
	if (!available || hot < 0 || hot >= 550 || !last || now < last || now - last > 500000) {
		cool_since = 0;
		ready = false;
	}
	if (available && !ready && hot >= 0 && hot <= 535) {
		if (!cool_since)
			cool_since = now;
		ready = now - cool_since >= 1500000;
	} else if (!ready) {
		cool_since = 0;
	}
	last = now;
	const unsigned state = v640_trial.gestures ? 2 : ready ? 1 : 0;
	const uint64_t value = hot < 0 || hot > 999 ? 0 :
	    (now << 12) | ((uint64_t)state << 10) | (unsigned)hot;
	__atomic_store_n(&darwin_bench_cue, value, __ATOMIC_RELEASE);
}

static bool
v640_bench_run(uint64_t now)
{
	int32_t hot = -1;
	const unsigned row = v640_dcvs.level;
	const uint32_t down = __atomic_load_n(&darwin_bench_down, __ATOMIC_ACQUIRE);
	uint64_t ns;
	absolutetime_to_nanoseconds(__atomic_load_n(&darwin_touch_last, __ATOMIC_ACQUIRE), &ns);
	const uint64_t touch = ns / 1000;
	if (row < 1 || row > 5 || !v640_bw_accepted || !v640_dcvs.ready ||
	    !v640_native_touch_dcvs || !v640_touch_boost || !v640_dcvs_check(&hot))
		return false;
	const uint32_t rp = v640_rx_read(V640_CP_RPTR), wp = v640_rx_read(V640_CP_WPTR);
	if (v640_io_failed || rp >= RING_WORDS || wp >= RING_WORDS)
		return false;
	if (v640_bench_physical)
		v640_publish_cue(now, hot, rp == wp && !down && !touch && row == 1 &&
		    v640_trial.phase == V640_WAIT && v640_dcvs.seq <= 32);
	if (rp != wp)
		return true;
	if (down != v640_trial.last) {
		v640_trial.last = down;
		printf("nabu-ui: seen=%u row=%u at=%llu hot=%d fence=%u\n", down, row, now, hot, gpu_timed);
	}
	if (v640_bench_physical && v640_trial.phase == V640_LOW) {
		if (row != 1 || v640_dcvs.seq != 16 || down || !v640_bench_sample(&hot))
			return false;
		v640_trial.phase = V640_WAIT;
		printf("nabu-ui: physical-only seq=16 row=1 at=%llu hot=%d\n", now_us(), hot);
	}
	if (v640_bench_ui_only && v640_trial.phase == V640_LOW) {
		if (row != 1 || v640_dcvs.seq != 16 || !v640_bench_sample(&hot))
			return false;
		v640_trial.phase = V640_UI;
		printf("nabu-ui: isolated seq=16 row=1 at=%llu hot=%d\n", now_us(), hot);
	}
	switch (v640_trial.phase) {
	case V640_LOW:
	case V640_STRESS:
		return v640_bench_load(now, hot);
	case V640_RAMP:
		if (hot >= 580 || gpu_fence) {
			v640_trial.phase = V640_RETURN;
			return true;
		}
		if (!v640_bench_step(row + 1, 0))
			return false;
		if (row == 4)
			v640_trial.phase = V640_STRESS;
		return true;
	case V640_RETURN:
	case V640_FALL:
	case V640_COOL:
		if (row > 1 && !v640_bench_step(row - 1, 0))
			return false;
		if (row <= 2) {
			printf("nabu-rest: phase=%u at=%llu seq=%u fence=%u hot=%d\n",
			    (unsigned)v640_trial.phase, now_us(), v640_dcvs.seq, gpu_timed, hot);
			v640_trial.phase = v640_trial.phase == V640_RETURN ? (v640_bench_long ? V640_DONE : V640_UI) :
			    v640_trial.phase == V640_FALL ? V640_WAIT : V640_DONE;
			if (v640_bench_physical && v640_trial.phase == V640_DONE &&
			    v640_trial.gestures < 3 && v640_dcvs.seq <= 32)
				v640_trial.phase = V640_QUIET;
			v640_trial.tick = now;
			v640_trial.began = 0;
		}
		return true;
	case V640_UI:
		if (down < 9)
			return true;
		v640_trial.phase = V640_TEST;
		v640_trial.began = now;
		/* fall through */
	case V640_TEST:
		if (down >= 17 || hot >= 580 || now - v640_trial.began >= 21000000) {
			if (!v640_bench_sample(&hot))
				return false;
			v640_trial.phase = V640_FALL;
			return true;
		}
		if (row < 5)
			return v640_bench_step(row + 1, 0);
		if (now - v640_trial.measured >= 4000000) {
			if (!v640_bench_sample(&hot))
				return false;
			if (hot >= 580)
				v640_trial.phase = V640_FALL;
		}
		return true;
	case V640_QUIET:
		/* Do not turn a single long drag into multiple boosts. */
		if (now >= touch && now - touch >= 250000 && now - v640_trial.tick >= 250000)
			v640_trial.phase = V640_WAIT;
		return true;
	case V640_WAIT:
		if ((v640_bench_physical ? down != 0 : down < 22) ||
		    hot >= 560 || !touch || touch > now || now - touch >= 250000)
			return true;
		++v640_trial.gestures;
		v640_trial.phase = V640_DRAG;
		v640_trial.began = now;
		/* fall through */
	case V640_DRAG:
		if (hot >= 580 || !touch || touch > now || now - touch >= 250000 ||
		    now - v640_trial.began >= 2000000) {
			if (!v640_bench_sample(&hot))
				return false;
			v640_trial.phase = V640_COOL;
			return true;
		}
		if (row < 5)
			return v640_bench_step(row + 1, touch);
		return true;
	default:
		return false;
	}
}

static bool
v640_bench_tick(uint64_t now)
{
	if (!v640_bench_run(now)) {
		if (v640_bench_physical)
			__atomic_store_n(&darwin_bench_cue, 0, __ATOMIC_RELEASE);
		v640_dcvs.failed = true;
		__atomic_store_n(&a640_native_runtime_faulted, true, __ATOMIC_RELEASE);
		darwin_loader_request_stop();
		printf("nabu-soak: aborted phase=%u seq=%u row=%u batches=%u\n", (unsigned)v640_trial.phase,
		    v640_dcvs.seq, v640_dcvs.level, v640_trial.batches);
		return false;
	}
	v640_bench_fast = v640_trial.phase == V640_LOW || v640_trial.phase == V640_STRESS;
	if (v640_trial.phase == V640_DONE) {
		v640_dcvs.ready = false;
		return false;
	}
	return true;
}

