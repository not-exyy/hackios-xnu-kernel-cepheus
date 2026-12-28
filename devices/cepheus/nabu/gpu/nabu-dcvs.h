/* SPDX-License-Identifier: APSL-2.0
 * 2026-12-24: adapt sample_boot_gx, gpu_dcvs_vote and adreno_dcvs_next_level
 * from hxfuxyy/iPadOS-nabu d625f98 to Mi 9's retained HFI allocation.
 * Read-only RX2 diagnostics or an explicitly enabled renewable UI owner.
 */
extern bool board_gpu_dcvs_tick(bool (*tick)(void));
extern void darwin_loader_request_stop(void);
extern uint64_t darwin_touch_last;
#if CONFIG_QCOM_THERMAL
extern bool darwin_thermal_gx_sample(int32_t *tenths);
#endif
static bool v640_dcvs_lease_ok(void);
static bool v640_bw_tick(uint64_t now);
#ifdef V640_BENCH
static bool v640_bench_tick(uint64_t now);
static bool v640_bench_fast;
static uint32_t v640_bench_pause = 1;
static uint64_t v640_bench_deadline;
#endif
static const uint32_t v640_bw_hz[] = { 0, 257000000, 345000000, 427000000, 499200000, 585000000 };

static bool
v640_bw_running(void)
{
	return v640_native_bw && v640_bw_accepted;
}

static bool
v640_dcvs_running(void)
{
	return v640_native_dcvs;
}

static struct {
	struct v640_smmu_report *report;
	struct v640_gmu_memory *memory;
	uint32_t cb, seq, level, down, changes;
	uint64_t window, busy, peak;
	bool ready, failed, loaded;
} v640_dcvs;

static bool
v640_dcvs_check(int32_t *hot)
{
#if CONFIG_QCOM_THERMAL
	struct v640_smmu_report *r = v640_dcvs.report;
	return v640_native_dcvs && !v640_dcvs.failed && r && v640_dcvs.memory &&
	    !darwin_loader_stop_requested() && v640_dcvs_lease_ok() &&
	    darwin_thermal_gx_sample(hot) && !v640_io_failed &&
	    r->worker_status == V640_WORKER_OK && r->gpu_gx.oob_sent &&
	    r->gpu_gx.oob_irq && !r->gpu_gx.oob_release &&
	    v640_gx_sample(r, v640_dcvs.cb, true) &&
	    (r->gpu_gx.gdscr_after & (1u << 31)) && !(r->gpu_gx.status_after & 0xc0) &&
	    r->gmu_boot.version == 0x20000001 && (r->gmu_boot.hfi & 1) &&
	    !(r->gmu_boot.irq & 1) && !darwin_loader_stop_requested();
#else
	(void)hot;
	return false;
#endif
}

/* HFI responses have an independent sequence number. The echoed command
 * must match all 32 bits. Never retry a command with an uncertain result. */
static bool
v640_dcvs_vote(uint32_t level, bool runtime)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	struct v640_hfi_reply reply = { 0 };
	int32_t before = -1, after = -1;
	/* High rows require either the isolated no-CP sweep, or an ACKed
	 * 12-row interconnect table with the interactive or bounded policy. */
	const bool bw = v640_bw_running();
	unsigned limit = 40;
#ifdef V640_INTERACTIVE
	if (v640_interactive) {
		if (!runtime || !bw || v640_dcvs.seq + level > 0xfff)
			return false;
		limit = 0xfff;
	}
#endif
	if (!level || level > 5 || v640_dcvs.seq >= 0xfff ||
	    (v640_native_bw && (!bw || runtime != v640_dcvs.ready || v640_dcvs.seq >= limit)) ||
	    (level > 2 && !bw && (runtime || !v640_native_sweep || v640_dcvs.ready)) ||
	    (level + 1 != v640_dcvs.level && v640_dcvs.level + 1 != level) ||
	    !v640_dcvs_check(&before) || (level == 2 && before >= 620 && v640_dcvs.level == 1) ||
	    (level > 2 && level > v640_dcvs.level && before >= (bw && runtime ? 590 : 500)))
		return false;
	const uint32_t header = (++v640_dcvs.seq << 20) | 0x41e;
	const uint32_t msg[] = { header, 1, level, bw ? v640_bw_row[level] : 0xff };
	const uint32_t target = v640_bw_hz[level];
	if (!v640_boot_send(v640_dcvs.report, v640_dcvs.cb, v640_dcvs.memory, msg, 4, &reply) ||
	    (reply.ack & 0xfffff) != 0x1031e || reply.echo != header || reply.verdict) {
		printf("nabu-dcvs: HFI rejected request=%#x ack=%#x echo=%#x verdict=%u\n",
		    header, reply.ack, reply.echo, reply.verdict);
		return false;
	}
	v640_rx_delay(1000);
	if (!v640_dcvs_check(&after))
		return false;
	const uint32_t hz = v640_measure(&io, 0x0b);
	if (!v640_dcvs_check(&after))
		return false;
	printf("nabu-dcvs: %s seq=%u row=%u ack=%#x echo=%#x verdict=%u measured_hz=%u hot=%d/%d\n",
	    runtime ? "load" : "boot", v640_dcvs.seq, level, reply.ack, reply.echo, reply.verdict, hz, before, after);
	if (hz < target - 10000000u || hz > target + 10000000u)
		return false;
	if (bw)
		printf("nabu-bw: vote seq=%u row=%u index=%u ib_kbps=%u\n", v640_dcvs.seq,
		    level, msg[3], v640_ib_kbps[msg[3]]);
	v640_dcvs.level = level;
	v640_dcvs.report->gpu_gx.hz = hz;
	return true;
}

static bool
v640_dcvs_probe(struct v640_smmu_report *r, uint32_t cb, struct v640_gmu_memory *m)
{
	int32_t hot = -1;
	if (!v640_native_dcvs)
		return true;
	v640_dcvs.report = r;
	v640_dcvs.memory = m;
	v640_dcvs.cb = cb;
	v640_dcvs.seq = 6; /* START was the last message */
	v640_dcvs.level = 1;
	uint32_t hz = r->gpu_gx.hz;
#ifdef V640_INTERACTIVE
	if (v640_interactive) {
		/* Do not start TSENS early or run synthetic loads in the UI.
		 * The normal thermal driver must be ready before any promotion. */
		if (!v640_bw_running() || !v640_dcvs_lease_ok() || darwin_loader_stop_requested() ||
		    hz < 247000000u || hz > 267000000u || r->gpu_gx.ack[2] != 0x0041031e ||
		    r->gpu_gx.echo[2] != 0x0050041e || r->gpu_gx.verdict[2])
			return false;
		printf("nabu-interactive: baseline seq=6 row=1 index=%u measured_hz=%u\n", v640_bw_row[1], hz);
		return true;
	}
#endif
	if (!v640_dcvs_check(&hot) || hot >= 620 || hz < 247000000u || hz > 267000000u ||
	    r->gpu_gx.ack[2] != 0x0041031e || r->gpu_gx.echo[2] != 0x0050041e || r->gpu_gx.verdict[2])
		return false;
	printf("nabu-dcvs: baseline row=1 measured_hz=%u hot=%d\n", hz, hot);
	/* The GMU chooses the stock GFX corner. Use the matching bus index in the BW test,
	 * ascend one row at a time, and restore row 1 before ZAP and CP. */
	const uint32_t top = v640_native_sweep ? 5 : 2;
	for (uint32_t row = 2; row <= top; ++row)
		if (!v640_dcvs_vote(row, false))
			return false;
	for (uint32_t row = top - 1; row; --row)
		if (!v640_dcvs_vote(row, false))
			return false;
	return true;
}

/* Nabu's 16 ms fast up, 100 ms window, 60% target, 4.5 ms peak and
 * three cool windows. Two verified rows only. Units are 19.2 MHz CP ticks
 * and wall microseconds. Integer comparisons avoid a rounded percent. */
static unsigned
v640_dcvs_next(unsigned current, uint64_t us, uint64_t busy, uint64_t peak,
    unsigned *down, bool *reset)
{
	*reset = us >= 100000;
	if (us > 1000000 || busy > 19200000 || peak > busy) {
		*down = 0;
		*reset = true;
		return 1;
	}
	const unsigned mhz = current == 2 ? 345 : 257;
	const bool demand = peak * mhz > 86400ull * 257 ||
	    (us >= 16000 && busy * 125 * mhz > us * 1440 * 257);
	if (demand) {
		*down = 0;
		*reset = *reset || current == 1;
		return 2;
	}
	if (*reset && current == 2 && ++*down >= 3) {
		*down = 0;
		return 1;
	}
	return current;
}

static void
v640_dcvs_cost(uint64_t begin, uint64_t end)
{
	if (!v640_dcvs.ready || end <= begin || end - begin > 19200000)
		return;
	uint64_t ticks = end - begin;
	if (v640_dcvs.busy <= 19200000)
		v640_dcvs.busy += ticks;
	if (ticks > v640_dcvs.peak)
		v640_dcvs.peak = ticks;
}

#ifdef V640_INTERACTIVE
#include "nabu-interactive.h"
#endif

/* gGPULock serializes all access to gpu_times, submissions and shutdown.
 * Only change an idle ring, never block an in-flight packet on a clock vote.
 * Allow up to 32 pairs with touch, six otherwise. Stop at 257 MHz. */
static bool
v640_dcvs_tick_locked(void)
{
	if (!gpu_kept || !a640_native_runtime_active || darwin_loader_stop_requested() ||
	    __atomic_load_n(&a640_native_runtime_faulted, __ATOMIC_ACQUIRE))
		return false;
	gpu_times();
	if (gpu_timed != gpu_fence)
		return true;
#ifdef V640_INTERACTIVE
	if (v640_interactive)
		return v640_ui_tick(now_us());
#endif
#ifdef V640_BENCH
	if (v640_native_bench)
		return v640_bench_tick(now_us());
#endif
	if (v640_native_bw)
		return v640_bw_tick(now_us());
	/* Only the hardware input path publishes touch_last. Keep the same
	 * lock order: never take the touch mutex or send HFI from input.c. */
	uint64_t touch_us = 0;
	if (v640_touch_boost) {
		uint64_t ns;
		absolutetime_to_nanoseconds(__atomic_load_n(&darwin_touch_last, __ATOMIC_ACQUIRE), &ns);
		touch_us = ns / 1000;
	}
	uint64_t now = now_us();
	uint64_t elapsed = now - v640_dcvs.window;
	bool reset;
	unsigned down = v640_dcvs.down;
	unsigned level = v640_dcvs_next(v640_dcvs.level, elapsed, v640_dcvs.busy,
	    v640_dcvs.peak, &down, &reset);
	/* Nabu's wake boost, triggered here by physical FTM5 activity. In this
	 * isolated profile startup animation cannot exhaust the cycle limit.
	 * Demand can sustain an existing boost briefly after a swipe ends. */
	if (v640_touch_boost) {
		bool fresh = touch_us && now >= touch_us && now - touch_us < 250000;
		if (fresh) {
			level = 2;
			down = 0;
			reset = reset || v640_dcvs.level == 1;
		} else if (v640_dcvs.level == 1 || !touch_us || now < touch_us || now - touch_us >= 1000000) {
			level = 1;
			down = 0;
			reset = reset || v640_dcvs.level == 2;
		}
	}
	if (level != v640_dcvs.level || (v640_dcvs.level == 2 && reset)) {
		int32_t hot = -1;
		if (!v640_dcvs_check(&hot))
			goto fail;
		/* Do not raise a warm part. Drop early to leave thermal margin. */
		if (hot >= 600) {
			level = 1;
			down = 0;
			reset = true;
		}
		if (level != v640_dcvs.level) {
			const uint32_t rp = v640_rx_read(V640_CP_RPTR), wp = v640_rx_read(V640_CP_WPTR);
			if (v640_io_failed || rp >= 8192 || wp >= 8192)
				goto fail;
			if (rp != wp)
				return true;
			printf("nabu-dcvs: policy window_us=%llu busy_ticks=%llu peak_ticks=%llu from=%u to=%u\n",
			    elapsed, v640_dcvs.busy, v640_dcvs.peak, v640_dcvs.level, level);
			if (!v640_dcvs_vote(level, true))
				goto fail;
			if (v640_touch_boost)
				printf("nabu-input: seq=%u event_us=%llu poll_us=%llu measured_us=%llu row=%u\n",
				    v640_dcvs.seq, touch_us, now, now_us(), level);
			bzero(&a640_cp_load, sizeof(a640_cp_load));
			__atomic_store_n(&core_khz, level == 2 ? 345000u : 257000u, __ATOMIC_RELEASE);
			++v640_dcvs.changes;
		}
	}
	/* A busy ring defers the decision without consuming a cool window. */
	v640_dcvs.down = down;
	if (reset) {
		v640_dcvs.window = now_us();
		v640_dcvs.busy = v640_dcvs.peak = 0;
	}
	if (v640_dcvs.changes >= (v640_native_touch_dcvs ? 64u : 12u) && v640_dcvs.level == 1) {
		v640_dcvs.ready = false;
		printf("nabu-dcvs: complete at 257 MHz\n");
		return false;
	}
	return true;
fail:
	v640_dcvs.failed = true;
	__atomic_store_n(&a640_native_runtime_faulted, true, __ATOMIC_RELEASE);
	darwin_loader_request_stop();
	printf("nabu-dcvs: aborted, requesting cold reset\n");
	return false;
}

static void
v640_dcvs_worker(__unused void *arg, __unused wait_result_t result)
{
	for (;;) {
#ifdef V640_BENCH
		sleep_ms(v640_bench_fast ? v640_bench_pause : 25);
		/* Keep an absolute timeout even if the client never releases the ring. */
		if (v640_native_bench && v640_bench_deadline && now_us() >= v640_bench_deadline) {
			__atomic_store_n(&a640_native_runtime_faulted, true, __ATOMIC_RELEASE);
			printf("nabu-soak: deadline expired, stopping\n");
			darwin_loader_request_stop();
			return;
		}
#else
		sleep_ms(25);
#endif
#ifdef V640_INTERACTIVE
		if (v640_interactive) {
			if (darwin_loader_stop_requested() || !v640_ui_poll(v640_dcvs_tick_locked))
				return;
			continue;
		}
#endif
		if (darwin_loader_stop_requested() || !board_gpu_dcvs_tick(v640_dcvs_tick_locked))
			return;
	}
}

static bool
v640_dcvs_start(void)
{
	thread_t worker;
	if (kernel_thread_start(v640_dcvs_worker, NULL, &worker) != KERN_SUCCESS)
		return false;
	thread_set_thread_name(worker, "a640-dcvs");
	thread_deallocate(worker);
	return true;
}

