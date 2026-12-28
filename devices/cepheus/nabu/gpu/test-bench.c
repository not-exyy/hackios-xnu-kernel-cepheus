/* Run the actual benchmark state machine on a monotonic model clock. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define RING_WORDS 8192u
#define V640_SOAK_REPS 256u
#define V640_CP_RPTR 1
#define V640_CP_WPTR 2
#ifndef bzero
#define bzero(p, n) memset((p), 0, (n))
#endif
static uint32_t gpu_timed, gpu_fence, ring_at = 3012, core_khz, a640_cp_load;
static uint64_t darwin_touch_last, v640_bench_deadline, clk;
static int32_t temperature = 420;
static bool ring_busy, v640_bench_long;
static uint32_t v640_bench_pause = 1;
static bool v640_native_touch_dcvs = true, v640_touch_boost = true, v640_bw_accepted = true;
static bool v640_bench_physical, v640_bench_ui_only, v640_bench_fast, a640_native_runtime_faulted, v640_io_failed, stopped, bad;
uint32_t darwin_bench_down;
uint64_t darwin_bench_cue;
static const uint32_t v640_bw_hz[] = {0, 257000000, 345000000, 427000000, 499200000, 585000000};
static struct { uint32_t level, seq; bool ready, failed; uint64_t window, busy, peak; } v640_dcvs;
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *b) { *b = a * 1000; }
static uint64_t now_us(void) { return clk; }
static void darwin_loader_request_stop(void) { stopped = true; }
static bool v640_dcvs_check(int32_t *p) { *p = temperature; return true; }
static bool v640_dcvs_vote(uint32_t r, bool runtime)
{
	assert(runtime && v640_dcvs.seq < 40 && r && r <= 5);
	assert(r + 1 == v640_dcvs.level || r == v640_dcvs.level + 1);
	v640_dcvs.level = r;
	v640_dcvs.seq++;
	return true;
}
static bool v640_bw_end_read(uint32_t r, uint32_t *hz, int32_t *t)
{
	*hz = v640_bw_hz[r];
	return v640_dcvs_check(t);
}
static uint32_t v640_rx_read(uint32_t r)
{
	return ring_busy && r == V640_CP_WPTR ? (ring_at + 4) % RING_WORDS : ring_at;
}
static bool v640_soak_batch(uint32_t *ticks)
{
	clk += 1000;
	*ticks = 13000;
	return !bad;
}
static char line[256];
#define printf(...) ((void)snprintf(line, sizeof(line), __VA_ARGS__))
#include "nabu-bench.h"
#undef printf
static bool tick(void)
{
	clk += v640_bench_fast ? v640_bench_pause * 1000 : 25000;
	assert(!v640_bench_deadline || clk < v640_bench_deadline);
	return v640_bench_tick(clk);
}
static void reset(void)
{
	memset(&v640_trial, 0, sizeof(v640_trial));
	v640_dcvs.level = 1;
	v640_dcvs.ready = true;
	v640_dcvs.seq = 16;
	v640_bench_deadline = darwin_touch_last = darwin_bench_down = 0;
	temperature = 420;
	ring_busy = false;
}
static void test_cue(void)
{
#define CUE ((darwin_bench_cue >> 10) & 3)
	for (uint64_t t = 25000; t <= 1500000; t += 25000) {
		v640_publish_cue(t, 535, true);
		assert(CUE == 0);
	}
	v640_publish_cue(1525000, 535, true);
	assert(CUE == 1 && (darwin_bench_cue & 1023) == 535 && (darwin_bench_cue >> 12) == 1525000);
	v640_publish_cue(1550000, 549, true);
	assert(CUE == 1);
	v640_publish_cue(1575000, 550, true);
	assert(CUE == 0);
	v640_publish_cue(1600000, 510, true);
	v640_publish_cue(3200000, 510, true);
	assert(CUE == 0); /* Stale interval. */
	v640_publish_cue(3300000, 500, false);
	assert(CUE == 0);
	v640_trial.gestures = 1;
	v640_publish_cue(3400000, 520, true);
	assert(CUE == 2);
	v640_publish_cue(3500000, -1, false);
	assert(!darwin_bench_cue);
#undef CUE
}

int main(void)
{
	test_cue();
	reset();
	while (v640_trial.phase != V640_UI) assert(tick() && clk < 50000000);
	assert(v640_dcvs.seq == 24 && core_khz == 257000 && !v640_bench_deadline);
	assert(v640_trial.batches >= 39000 && v640_trial.ticks == 13000ull * v640_trial.batches);
	for (unsigned n = 1; n <= 22; n++) {
		darwin_bench_down = n;
		for (unsigned j = 0; j < 100; ++j) assert(tick());
		assert(core_khz == (n >= 9 && n <= 16 ? 585000 : 257000));
	}
	assert(v640_dcvs.seq == 32 && !v640_bench_deadline);
	darwin_touch_last = clk - 250000;
	assert(tick() && v640_dcvs.seq == 32);
	for (unsigned i = 0; i < 10; i++) {
		darwin_touch_last = clk;
		assert(tick());
	}
	assert(core_khz == 585000);
	while (tick()) assert(clk - darwin_touch_last < 500000);
	assert(core_khz == 257000 && !v640_bench_deadline && v640_dcvs.seq == 40 && !stopped);
	reset();
	assert(tick());
	temperature = 580;
	assert(tick() && v640_trial.phase == V640_RETURN && v640_dcvs.seq == 16);
	reset();
	v640_bench_ui_only = true;
	assert(tick() && v640_trial.phase == V640_UI && !v640_trial.batches && v640_dcvs.seq == 16);
	darwin_bench_down = 9;
	for (unsigned j = 0; j < 5; j++) assert(tick());
	assert(core_khz == 585000 && v640_dcvs.seq == 20);
	temperature = 580;
	for (unsigned j = 0; j < 5; j++) assert(tick());
	assert(core_khz == 257000 && v640_dcvs.seq == 24);
	reset();
	v640_bench_ui_only = false;
	v640_bench_physical = true;
	assert(tick() && v640_trial.phase == V640_WAIT && v640_dcvs.seq == 16);
	darwin_bench_down = 1;
	assert(tick() && core_khz == 257000);
	darwin_bench_down = 0;
	/* Delayed work must not convert stale activity into a boost. */
	ring_busy = true;
	darwin_touch_last = clk;
	for (unsigned i = 0; i < 12; ++i) assert(tick() && v640_dcvs.seq == 16);
	ring_busy = false;
	assert(tick() && v640_dcvs.seq == 16 && !v640_trial.gestures);
	for (unsigned gesture = 1; gesture <= 3; gesture++) {
		for (unsigned i = 0; i < (gesture == 1 ? 110u : 10u); i++) {
			darwin_touch_last = clk;
			assert(tick());
			if (i == 4) assert(core_khz == 585000);
		}
		darwin_touch_last = 0;
		for (unsigned i = 0; i < 20; i++) {
			if (!tick()) {
				assert(gesture == 3 && v640_trial.phase == V640_DONE);
				break;
			}
		}
		assert(v640_dcvs.seq == 16 + gesture * 8 && core_khz == 257000 && !v640_bench_deadline);
	}
	assert(v640_trial.gestures == 3 && !stopped && !v640_dcvs.ready);
	reset();
	v640_bench_physical = false;
	v640_bench_long = true;
	while (v640_trial.phase != V640_STRESS) assert(tick());
	const uint64_t ramp = clk;
	for (unsigned s = 0; s < 4; ++s) {
		temperature = 500 + 20*s;
		assert(tick() && v640_trial.stage == s && v640_trial.bins[s]);
	}
	temperature = 550;
	assert(tick() && v640_trial.stage == 3);
	temperature = 540;
	assert(tick() && v640_trial.stage == 2);
	temperature = 500;
	while (tick()) assert(clk-ramp < 184000000);
	assert(clk-ramp >= 180000000 && v640_dcvs.seq == 24 && core_khz == 257000);
	assert(!v640_bench_deadline && !stopped && v640_trial.phase == V640_DONE);
	reset();
	v640_bench_long = false;
	bad = true;
	assert(!tick() && stopped && a640_native_runtime_faulted);
	puts("Soak, paired UI, physical-only touch, hot stop and failed batch passed");
	return 0;
}

