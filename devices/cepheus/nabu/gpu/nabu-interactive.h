/* SPDX-License-Identifier: APSL-2.0
 * Interactive A640 runtime, no benchmark or boot sweep. Only this worker
 * changes the level. The input driver publishes a qualified motion timestamp
 * and clears it on release. The RPMh lock also serializes RX2 lease renewal.
 */
extern bool darwin_thermal_ui_ready(void);
extern bool darwin_backlight_awake(void);
extern lck_mtx_t darwin_rsc_lock;

static struct {
	uint64_t began, deadline;
	bool falling, wait_release;
} v640_ui;

static bool
v640_ui_fail(void)
{
	v640_dcvs.failed = true;
	__atomic_store_n(&a640_native_runtime_faulted, true, __ATOMIC_RELEASE);
	printf("nabu-interactive: failed seq=%u row=%u\n", v640_dcvs.seq, v640_dcvs.level);
	darwin_loader_request_stop();
	return false;
}

/* Called with RPMh and GPU locks held, all submissions fenced. */
static bool
v640_ui_tick(uint64_t now)
{
	const uint32_t row = v640_dcvs.level;
	if (!v640_dcvs.ready || row < 1 || row > 5 || !v640_bw_running() ||
	    !v640_native_touch_dcvs || !v640_touch_boost)
		return v640_ui_fail();
	uint64_t ns;
	absolutetime_to_nanoseconds(__atomic_load_n(&darwin_touch_last, __ATOMIC_ACQUIRE), &ns);
	const uint64_t event = ns / 1000;
	const bool fresh = event && event <= now && now - event < 250000;
	if (row == 1) {
		/* Do not consume the last 12-bit HFI IDs on a partial climb.
		 * Leave the compositor running at its stock floor on exhaustion. */
		if (v640_dcvs.seq > 0xfff - 8) {
			v640_dcvs.ready = false;
			printf("nabu-interactive: HFI budget exhausted at 257 MHz seq=%u\n", v640_dcvs.seq);
			return false;
		}
		if (!event)
			v640_ui.wait_release = false;
		if (v640_ui.wait_release || !fresh)
			return true;
		if (!darwin_thermal_ui_ready() || !darwin_backlight_awake()) {
			v640_ui.wait_release = true;
			return true;
		}
	}
	int32_t hot = -1;
	if (!darwin_thermal_ui_ready() || !v640_dcvs_check(&hot))
		return v640_ui_fail();
	if (row == 1 && hot >= 560) {
		v640_ui.wait_release = true;
		printf("nabu-interactive: suppressed hot=%d at=%llu\n", hot, now);
		return true;
	}
	if (row > 1 && (!fresh || hot >= 580 || !darwin_backlight_awake() ||
	    now < v640_ui.began || now - v640_ui.began >= 2000000))
		v640_ui.falling = true;
	if (row == 5 && !v640_ui.falling)
		return true;
	const uint32_t rp = v640_rx_read(V640_CP_RPTR), wp = v640_rx_read(V640_CP_WPTR);
	if (v640_io_failed || rp >= RING_WORDS || wp >= RING_WORDS)
		return v640_ui_fail();
	if (rp != wp)
		return true;
	if (row == 1) {
		v640_ui.began = now;
		v640_ui.deadline = now + 4000000;
	}
	const unsigned next = v640_ui.falling ? row - 1 : row + 1;
	if (!v640_dcvs_vote(next, true))
		return v640_ui_fail();
	bzero(&a640_cp_load, sizeof(a640_cp_load));
	__atomic_store_n(&core_khz, v640_bw_hz[next] / 1000, __ATOMIC_RELEASE);
	v640_dcvs.busy = v640_dcvs.peak = 0;
	v640_dcvs.window = now_us();
	printf("nabu-interactive: seq=%u row=%u at=%llu event=%llu fence=%u\n",
	    v640_dcvs.seq, next, v640_dcvs.window, v640_ui.falling ? 0ull : event, gpu_timed);
	if (next == 1) {
		v640_ui.deadline = 0;
		v640_ui.falling = false;
		v640_ui.wait_release = event != 0;
	}
	return true;
}

/* No GPU or RPMh lock in the idle path. A contended lock must not block
 * the deadline check. Never acquire RPMh while holding gGPULock. */
static bool
v640_ui_poll(bool (*tick)(void))
{
	if (v640_ui.deadline && now_us() >= v640_ui.deadline)
		return v640_ui_fail();
	if (!v640_ui.deadline && !__atomic_load_n(&darwin_touch_last, __ATOMIC_ACQUIRE)) {
		v640_ui.wait_release = false;
		return true;
	}
	if (!lck_mtx_try_lock(&darwin_rsc_lock)) {
		printf("nabu-interactive-busy: at=%llu\n", now_us());
		return true;
	}
	const bool keep = board_gpu_dcvs_tick(tick);
	lck_mtx_unlock(&darwin_rsc_lock);
	return keep;
}
