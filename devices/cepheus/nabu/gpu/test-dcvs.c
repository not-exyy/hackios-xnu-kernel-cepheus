/* SPDX-License-Identifier: APSL-2.0
 * Host-only A640 DCVS tests. All fixture data, clocks, registers, firmware
 * responses and worker callbacks are local. Never opens a device. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef NDEBUG
#error "DCVS tests require assertions"
#endif
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define V640_INTERACTIVE 1
#define CONFIG_QCOM_THERMAL 1
#define RING_WORDS 8192u
#ifndef bzero
#define bzero(p, n) memset((p), 0, (n))
#endif
enum { V640_WORKER_OK = 1, V640_CP_RPTR = 0x02c02018, V640_CP_WPTR = 0x02c0201c,
       CB = 0x02ca9000, KERN_SUCCESS = 0 };
struct v640_smmu_report {
    uint32_t worker_status;
    struct { uint32_t version, hfi, irq; } gmu_boot;
    struct {
        uint32_t oob_sent, oob_irq, oob_release, gdscr_after, status_after, hz;
        uint32_t ack[4], echo[4], verdict[4];
    } gpu_gx;
};
struct v640_gmu_memory { unsigned unused; };
struct v640_hfi_reply { uint32_t ack, echo, verdict, msg_write; };
struct a640_vayu_clock_io {
    uint32_t (*read)(uint32_t);
    void (*write)(uint32_t, uint32_t);
    void (*delay_us)(unsigned);
};

static struct v640_smmu_report report;
static struct v640_gmu_memory memory;
static bool v640_native_dcvs, v640_io_failed, gpu_kept, a640_native_runtime_active;
static bool a640_native_runtime_faulted, stopped, lease_ok;
static bool v640_native_sweep, v640_native_touch_dcvs;
static struct { uint64_t start, last, busy, peak; unsigned down_windows; } a640_cp_load;
static const uint32_t hz[] = {0, 257000000u, 345000000u, 427000000u, 499200000u, 585000000u};
static const unsigned sweep_rows[] = {2, 3, 4, 5, 4, 3, 2, 1};
enum { SWEEP_STEPS = sizeof(sweep_rows) / sizeof(*sweep_rows) };
static uint32_t override_hz;
static uint32_t core_khz, gpu_timed, gpu_fence, rptr, wptr;
static int32_t temperature;
static uint64_t wall;
static unsigned sends, delays, measures, stops, samples, polls, row[4096], initial_seq;
static bool v640_interactive, v640_native_bw, v640_bw_accepted;
static const unsigned v640_bw_row[] = {0, 3, 4, 6, 9, 11};
static enum { GOOD, BAD_ACK, STALE_ECHO, REJECTED, TIMEOUT, HOT_AFTER_ACK,
              COUNTER_TIMEOUT, WRONG_CLOCK } fault;
static unsigned fault_at, warm_after;

static uint64_t now_us(void) { return wall; }
static void gpu_times(void) {}
static bool v640_dcvs_lease_ok(void) { return lease_ok; }
static bool darwin_loader_stop_requested(void) { return stopped; }
void darwin_loader_request_stop(void) { stopped = true; ++stops; }
bool darwin_thermal_gx_sample(int32_t *hot)
{
    *hot = temperature;
    return temperature >= 0 && temperature < 700;
}
static bool v640_gx_sample(struct v640_smmu_report *r, uint32_t cb, bool after)
{
    assert(r == &report && cb == CB && after);
    ++samples;
    return true;
}
static uint32_t v640_rx_read(uint32_t address)
{
    assert(address == V640_CP_RPTR || address == V640_CP_WPTR);
    return address == V640_CP_RPTR ? rptr : wptr;
}
static void v640_rx_write(uint32_t address, uint32_t value)
{
    (void)address;
    (void)value;
    assert(0 && "Unexpected direct register write");
}

/* Try-lock model. No blocking, no GPU lock before RPMh. */
typedef int lck_mtx_t;
lck_mtx_t darwin_rsc_lock;
static bool rsc_busy, gpu_busy, rsc_owned, gpu_owned, thermal_ready, screen_on;
static unsigned rsc_attempts, gpu_attempts;
bool darwin_thermal_ui_ready(void) { return thermal_ready; }
bool darwin_backlight_awake(void) { return screen_on; }
static bool lck_mtx_try_lock(lck_mtx_t *lock)
{
    assert(lock == &darwin_rsc_lock && !rsc_owned && !gpu_owned);
    ++rsc_attempts;
    rsc_owned = !rsc_busy;
    return rsc_owned;
}
static void lck_mtx_unlock(lck_mtx_t *lock)
{
    assert(lock == &darwin_rsc_lock && rsc_owned && !gpu_owned);
    rsc_owned = false;
}
bool board_gpu_dcvs_tick(bool (*tick)(void))
{
    if (!v640_interactive) return tick();
    assert(rsc_owned && !gpu_owned);
    ++gpu_attempts;
    if (gpu_busy) return true;
    gpu_owned = true;
    bool keep = tick();
    gpu_owned = false;
    return keep;
}

static bool v640_boot_send(struct v640_smmu_report *r, uint32_t cb, struct v640_gmu_memory *m,
    const uint32_t *msg, unsigned count, struct v640_hfi_reply *reply)
{
    assert(r == &report && m == &memory && cb == CB && count == 4);
    assert(!stopped && lease_ok && sends < sizeof(row) / sizeof(*row) && !v640_io_failed);
    assert(msg[0] == (((initial_seq + 1u + sends) << 20) | 0x41e));
    assert(msg[1] == 1 && msg[2] >= 1 && msg[2] <= 5);
    assert(msg[3] == (v640_interactive ? v640_bw_row[msg[2]] : 0xff));
    if (v640_interactive) {
        assert(rsc_owned && gpu_owned && a640_native_runtime_active && v640_bw_accepted);
    } else if (v640_native_sweep && !a640_native_runtime_active) {
        assert(sends < SWEEP_STEPS && msg[2] == sweep_rows[sends]);
    } else {
        assert(msg[2] <= 2);
    }
    row[sends++] = msg[2];
    /* The reply sequence is independent of the command sequence. */
    reply->ack = ((0x300u + sends) << 20) | 0x1031e;
    reply->echo = msg[0];
    reply->verdict = 0;
    if (sends == fault_at) {
        if (fault == TIMEOUT) return false;
        if (fault == BAD_ACK) reply->ack ^= 0x100;
        if (fault == STALE_ECHO) reply->echo ^= 1u << 20;
        if (fault == REJECTED) reply->verdict = 1;
        if (fault == HOT_AFTER_ACK) temperature = 700;
    }
    return true;
}
static void v640_rx_delay(unsigned us)
{
    assert(us == 1000 && sends == delays + 1);
    ++delays;
    wall += us;
}
static uint32_t v640_measure(const struct a640_vayu_clock_io *io, uint32_t mux)
{
    assert(io->read == v640_rx_read && io->write == v640_rx_write && io->delay_us == v640_rx_delay);
    assert(mux == 0x0b && sends == delays && measures + 1 == sends);
    ++measures;
    if (measures == warm_after) temperature = 500;
    if (sends == fault_at && fault == COUNTER_TIMEOUT) return 0;
    if (sends == fault_at && fault == WRONG_CLOCK) return 300000000;
    if (sends == fault_at && override_hz) return override_hz;
    return hz[row[sends - 1]] + (row[sends - 1] == 1 ? 288u : 120u);
}

/* Capture the worker entry without creating threads or sleeping. */
typedef int wait_result_t;
typedef void (*thread_t)(void *, wait_result_t);
static thread_t worker;
static int kernel_thread_start(thread_t fn, void *arg, thread_t *out)
{
    assert(!arg);
    *out = worker = fn;
    return KERN_SUCCESS;
}
static void thread_set_thread_name(thread_t fn, const char *name)
{
    assert(fn == worker && !strcmp(name, "a640-dcvs"));
}
static void thread_deallocate(thread_t fn) { assert(fn == worker); }
static void sleep_ms(unsigned ms) { assert(ms == 25 && ++polls <= 2); }

/* Keep the fault injection matrix quiet and retain printf format checking. */
static char trace[256];
#define printf(...) ((void)snprintf(trace, sizeof(trace), __VA_ARGS__))
static bool v640_touch_boost;
static const unsigned v640_ib_kbps[12] = {0};
static bool v640_bw_tick(uint64_t now) { (void)now; assert(0); return false; }
uint64_t darwin_touch_last;
static void absolutetime_to_nanoseconds(uint64_t at, uint64_t *ns) { *ns = at * 1000; }

#include "nabu-dcvs.h"
#undef printf

static void reset_model(void)
{
    memset(&v640_dcvs, 0, sizeof(v640_dcvs));
    memset(&v640_ui, 0, sizeof(v640_ui));
    v640_interactive = v640_native_bw = v640_bw_accepted = false;
    rsc_busy = gpu_busy = rsc_owned = gpu_owned = false;
    rsc_attempts = gpu_attempts = 0;
    initial_seq = 6;
    memset(&report, 0, sizeof(report));
    report.worker_status = V640_WORKER_OK;
    report.gmu_boot.version = 0x20000001;
    report.gmu_boot.hfi = 1;
    report.gpu_gx.gdscr_after = report.gpu_gx.oob_irq = 1u << 31;
    report.gpu_gx.oob_sent = 1;
    report.gpu_gx.hz = 257000288;
    report.gpu_gx.ack[2] = 0x0041031e;
    report.gpu_gx.echo[2] = 0x0050041e;
    core_khz = 257000;
    v640_native_dcvs = lease_ok = true;
    v640_native_sweep = v640_native_touch_dcvs = v640_touch_boost = false;
    darwin_touch_last = 0;
    memset(&a640_cp_load, 0, sizeof(a640_cp_load));
    override_hz = 0;
    v640_io_failed = stopped = a640_native_runtime_faulted = false;
    gpu_kept = a640_native_runtime_active = false;
    fault = GOOD;
    fault_at = 1;
    warm_after = 0;
    temperature = 400;
    gpu_timed = gpu_fence = wptr = rptr = 0;
    sends = delays = samples = measures = stops = polls = 0;
    wall = 100000;
    worker = NULL;
}
static bool probe(void) { return v640_dcvs_probe(&report, CB, &memory); }
static void runtime(void)
{
    reset_model();
    assert(v640_dcvs_running());
    assert(probe());
    assert(sends == 2 && measures == 2 && row[0] == 2 && row[1] == 1);
    assert(v640_dcvs.seq == 8 && v640_dcvs.level == 1 && report.gpu_gx.hz == 257000288);
    gpu_kept = a640_native_runtime_active = v640_dcvs.ready = true;
    v640_dcvs.window = wall;
}

static void test_probe(void)
{
    reset_model();
    v640_native_dcvs = false;
    assert(!v640_dcvs_running());
    assert(probe() && !sends && !samples && !measures && !v640_dcvs.ready);
    v640_dcvs_cost(1, 200000);
    assert(!v640_dcvs.busy && !v640_dcvs.peak);
    reset_model();
    stopped = true;
    assert(!probe() && !sends);
    reset_model();
    temperature = -1;
    assert(!probe() && !sends);
    reset_model();
    temperature = 620;
    assert(!probe() && !sends);
    reset_model();
    report.gpu_gx.hz = 267000001;
    assert(!probe() && !sends);
    reset_model();
    report.gpu_gx.echo[2] ^= 1;
    assert(!probe() && !sends);
    reset_model();
    report.gpu_gx.gdscr_after = 0;
    assert(!probe() && !sends);
    reset_model();
    report.gpu_gx.status_after = 0x40;
    assert(!probe() && !sends);
    reset_model();
    report.gpu_gx.oob_release = 1;
    assert(!probe() && !sends);
    reset_model();
    report.gmu_boot.irq = 1;
    assert(!probe() && !sends);
    for (unsigned i = BAD_ACK; i <= WRONG_CLOCK; ++i) {
        for (unsigned step = 1; step <= 2; ++step) {
            reset_model();
            fault = i;
            fault_at = step;
            assert(!probe() && sends == step && !v640_dcvs.ready);
            assert(measures == (i >= COUNTER_TIMEOUT ? step : step - 1));
            assert(v640_dcvs.level == (step == 1 ? 1u : 2u));
        }
    }
}

static void test_sweep(void)
{
    reset_model();
    v640_native_sweep = true;
    temperature = 499;
    assert(probe() && sends == SWEEP_STEPS && measures == sends && delays == sends);
    assert(v640_dcvs.seq == 6 + SWEEP_STEPS && v640_dcvs.level == 1);
    assert(report.gpu_gx.hz == 257000288 && !v640_dcvs.ready);
    assert(!memcmp(row, sweep_rows, sizeof(sweep_rows)));
    /* Use adjacent starting rows, so the step-size check alone cannot
     * account for rejection of a forbidden runtime or unrequested vote. */
    for (unsigned level = 3; level <= 6; ++level) {
        v640_dcvs.level = level - 1;
        assert(!v640_dcvs_vote(level, true));
        v640_dcvs.ready = true;
        assert(!v640_dcvs_vote(level, false));
        v640_dcvs.ready = false;
        v640_native_sweep = false;
        assert(!v640_dcvs_vote(level, false));
        v640_native_sweep = true;
    }
    v640_dcvs.level = 1;
    assert(!v640_dcvs_vote(3, false) && !v640_dcvs_vote(1, false));
    assert(sends == SWEEP_STEPS);

    /* 50 C must prevent the next upward vote above row 2. At the top,
     * a warm (but valid) sample must still permit the descent. */
    for (unsigned completed = 1; completed <= 4; ++completed) {
        reset_model();
        v640_native_sweep = true;
        warm_after = completed;
        if (completed < 4) {
            assert(!probe() && sends == completed && measures == completed);
            assert(v640_dcvs.level == completed + 1);
        } else {
            assert(probe() && sends == SWEEP_STEPS && v640_dcvs.level == 1);
        }
    }

    /* Fail each link independently, including each step of the return trip. */
    for (unsigned step = 1; step <= SWEEP_STEPS; ++step) {
        for (unsigned i = BAD_ACK; i <= WRONG_CLOCK; ++i) {
            reset_model();
            v640_native_sweep = true;
            fault = i;
            fault_at = step;
            assert(!probe() && sends == step && !v640_dcvs.ready);
            assert(measures == (i >= COUNTER_TIMEOUT ? step : step - 1));
            assert(v640_dcvs.level == (step == 1 ? 1u : sweep_rows[step - 2]));
        }
        /* At each boundary, compare the measured clock with the row, not
         * just the HFI result. The accepted band is closed at +/-10 MHz. */
        const uint32_t target = hz[sweep_rows[step - 1]];
        const uint32_t values[] = {target - 10000000u, target + 10000000u,
                                   target - 10000001u, target + 10000001u};
        for (unsigned i = 0; i < 4; ++i) {
            reset_model();
            v640_native_sweep = true;
            fault_at = step;
            override_hz = values[i];
            assert(probe() == (i < 2));
            assert(sends == (i < 2 ? SWEEP_STEPS : step) && sends == measures);
        }
    }
}

static void test_policy(void)
{
    unsigned down = 0;
    bool reset;
    assert(v640_dcvs_next(1, 15999, 184321, 80000, &down, &reset) == 1 && !reset);
    assert(v640_dcvs_next(1, 16000, 184320, 80000, &down, &reset) == 1 && !reset);
    assert(v640_dcvs_next(1, 16000, 184321, 80000, &down, &reset) == 2 && reset);
    assert(v640_dcvs_next(1, 5000, 86400, 86400, &down, &reset) == 1 && !reset);
    assert(v640_dcvs_next(1, 5000, 86401, 86401, &down, &reset) == 2 && reset);
    assert(v640_dcvs_next(2, 99999, 0, 0, &down, &reset) == 2 && !reset && !down);
    assert(v640_dcvs_next(2, 100000, 0, 0, &down, &reset) == 2 && reset && down == 1);
    assert(v640_dcvs_next(2, 100000, 86400, 86400, &down, &reset) == 2 && !down);
    assert(v640_dcvs_next(2, 1000001, 0, 0, &down, &reset) == 1 && reset);
    assert(v640_dcvs_next(2, 100000, UINT64_MAX, 0, &down, &reset) == 1 && reset);
    assert(v640_dcvs_next(2, 100000, 1, 2, &down, &reset) == 1 && reset);
}

static void demand(void)
{
    wall += 25000;
    v640_dcvs_cost(1, 86402);
}
static void test_runtime(void)
{
    runtime();
    v640_dcvs_cost(1, 0);
    v640_dcvs_cost(0, 19200001);
    assert(!v640_dcvs.busy && !v640_dcvs.peak);
    demand();
    gpu_fence = 1;
    assert(v640_dcvs_tick_locked() && sends == 2);
    gpu_timed = 1;
    wptr = 12;
    assert(v640_dcvs_tick_locked() && sends == 2);
    rptr = 12;
    temperature = 600;
    assert(v640_dcvs_tick_locked() && sends == 2 && core_khz == 257000);

    runtime();
    rptr = wptr = UINT32_MAX;
    demand();
    assert(!v640_dcvs_tick_locked() && sends == 2 && stops == 1);

    runtime();
    wptr = RING_WORDS;
    demand();
    assert(!v640_dcvs_tick_locked() && sends == 2 && stops == 1);

    runtime();
    assert(!v640_dcvs_vote(3, true) && !v640_dcvs_vote(0, true));
    v640_dcvs.seq = 0xfff;
    assert(!v640_dcvs_vote(2, true) && sends == 2);

    runtime();
    temperature = 599;
    demand();
    assert(v640_dcvs_tick_locked() && core_khz == 345000 && sends == 3);
    temperature = 600;
    wall += 100000;
    v640_dcvs_cost(0, 100000);
    assert(v640_dcvs_tick_locked() && core_khz == 257000 && sends == 4 && !stops);

    runtime();
    v640_touch_boost = v640_native_touch_dcvs = true;
    demand();
    assert(v640_dcvs_tick_locked() && sends == 2); /* No physical event. */
    darwin_touch_last = wall;
    temperature = 600;
    assert(v640_dcvs_tick_locked() && sends == 2);
    temperature = 430;
    wptr = 12;
    assert(v640_dcvs_tick_locked() && sends == 2);
    rptr = wptr;
    wall += 25000;
    assert(v640_dcvs_tick_locked() && sends == 3 && core_khz == 345000);
    wall += 200000;
    assert(v640_dcvs_tick_locked() && sends == 3);
    wall += 800000;
    demand();
    assert(v640_dcvs_tick_locked() && sends == 4 && core_khz == 257000);
    assert(v640_dcvs_tick_locked() && sends == 4); /* Stale touch. */

    /* Retain the third cool-window decision while the ring drains. */
    runtime();
    demand();
    assert(v640_dcvs_tick_locked() && core_khz == 345000);
    for (unsigned i = 0; i < 2; ++i) {
        wall += 100000;
        assert(v640_dcvs_tick_locked() && v640_dcvs.down == i + 1);
    }
    wptr = 12;
    wall += 100000;
    assert(v640_dcvs_tick_locked() && v640_dcvs.down == 2 && sends == 3);
    rptr = wptr;
    wall += 25000;
    assert(v640_dcvs_tick_locked() && core_khz == 257000 && sends == 4);

    for (unsigned touch = 0; touch <= 1; ++touch) {
        runtime();
        v640_native_touch_dcvs = touch != 0;
        const unsigned pairs = touch ? 32u : 6u;
        for (unsigned pair = 0; pair < pairs; ++pair) {
            demand();
            a640_cp_load.busy = 19200;
            assert(v640_dcvs_tick_locked() && core_khz == 345000);
            assert(!a640_cp_load.busy);
            for (unsigned i = 1; i <= 3; ++i) {
                wall += 100000;
                assert(v640_dcvs_tick_locked() == (pair + 1 != pairs || i != 3));
                assert(core_khz == (i == 3 ? 257000u : 345000u));
            }
            assert(sends == 2 + 2 * (pair + 1) && row[sends - 2] == 2 && row[sends - 1] == 1);
        }
        assert(measures == sends && v640_dcvs.changes == 2 * pairs);
        assert(!v640_dcvs.ready && !v640_dcvs.failed && !stops);
    }

    runtime();
    fault_at = 3;
    fault = TIMEOUT;
    demand();
    assert(!v640_dcvs_tick_locked() && sends == 3 && stops == 1);
    assert(v640_dcvs.failed && a640_native_runtime_faulted && core_khz == 257000);
    assert(!v640_dcvs_tick_locked() && sends == 3 && stops == 1);

    runtime();
    demand();
    temperature = 700;
    assert(v640_dcvs_start() && worker);
    worker(NULL, 0);
    assert(polls == 1 && stops == 1 && sends == 2 && v640_dcvs.failed);

    runtime();
    demand();
    lease_ok = false;
    assert(!v640_dcvs_tick_locked() && stops == 1 && sends == 2);
}
static void ui_setup(void)
{
    reset_model();
    v640_interactive = v640_native_bw = v640_bw_accepted = true;
    v640_native_touch_dcvs = v640_touch_boost = true;
    /* Boot must neither sample an uninitialized TSENS nor send a sweep. */
    thermal_ready = false;
    temperature = -1;
    assert(probe() && !samples && !sends && v640_dcvs.seq == 6 && v640_dcvs.level == 1);
    gpu_kept = a640_native_runtime_active = v640_dcvs.ready = true;
    v640_dcvs.window = wall;
    thermal_ready = screen_on = true;
    temperature = 400;
}

static bool ui_poll(uint64_t event)
{
    darwin_touch_last = event;
    bool keep = v640_ui_poll(v640_dcvs_tick_locked);
    assert(!rsc_owned && !gpu_owned);
    wall += 25000;
    return keep;
}

static void ui_step(bool touched, unsigned level)
{
    unsigned prior = sends;
    assert(ui_poll(touched ? wall : 0));
    assert(sends == prior + 1 && row[prior] == level && measures == sends);
    assert(v640_dcvs.level == level && core_khz == hz[level] / 1000);
    assert(!v640_dcvs.failed && !stops && !a640_native_runtime_faulted);
}

static void ui_cycle(void)
{
    for (unsigned i = 2; i <= 5; ++i) ui_step(true, i);
    unsigned prior = sends;
    assert(ui_poll(wall) && sends == prior && core_khz == 585000);
    for (unsigned i = 4; i; --i) ui_step(false, i);
    assert(!v640_ui.deadline && !v640_ui.falling && !v640_ui.wait_release);
}

static void test_ui_budget(void)
{
    /* Exercise every complete gesture from START until only one ID remains. */
    ui_setup();
    for (unsigned i = 1; i <= 511; ++i) {
        ui_cycle();
        assert(sends == 8 * i && v640_dcvs.seq == 6 + sends);
    }
    assert(!ui_poll(wall) && !v640_dcvs.ready && v640_dcvs.seq == 4094);
    assert(!stops && !a640_native_runtime_faulted && core_khz == 257000);

    /* Equality at the reservation boundary allows the final return to row 1. */
    ui_setup();
    v640_dcvs.seq = initial_seq = 0xfff - 8;
    ui_cycle();
    assert(v640_dcvs.seq == 0xfff && !ui_poll(wall) && sends == 8);
    assert(!v640_dcvs.ready && !stops && !a640_native_runtime_faulted);

    ui_setup();
    v640_dcvs.seq = initial_seq = 0xfff - 7;
    assert(!ui_poll(wall) && !sends && !v640_dcvs.ready && !stops);
}

static void test_ui_locks(void)
{
    ui_setup();
    assert(ui_poll(0) && !rsc_attempts && !gpu_attempts);
    rsc_busy = true;
    assert(ui_poll(wall) && rsc_attempts == 1 && !gpu_attempts && !sends);
    rsc_busy = false;
    gpu_busy = true;
    assert(ui_poll(wall) && gpu_attempts == 1 && !sends);
    gpu_busy = false;
    gpu_fence = 1;
    assert(ui_poll(wall) && !sends);
    gpu_timed = 1;
    wptr = 1;
    assert(ui_poll(wall) && !sends);
    rptr = 1;
    ui_step(true, 2);
    rsc_busy = true;
    wall = v640_ui.began + 4000000 - 25000;
    assert(ui_poll(0) && sends == 1);
    unsigned attempts = rsc_attempts;
    assert(wall == v640_ui.deadline);
    assert(!ui_poll(0) && rsc_attempts == attempts && sends == 1);
    assert(v640_dcvs.failed && a640_native_runtime_faulted && stops == 1);
}

static void test_ui_limits(void)
{
    ui_setup();
    wall = 500000;
    assert(ui_poll(wall + 1) && !sends);
    assert(ui_poll(wall - 250000) && !sends);
    ui_step(true, 2);
    assert(ui_poll(wall - 249999) && sends == 2 && v640_dcvs.level == 3);
    ui_step(false, 2);
    ui_step(false, 1);

    for (unsigned i = 0; i < 3; ++i) {
        ui_setup();
        if (i == 0) thermal_ready = false;
        if (i == 1) screen_on = false;
        if (i == 2) temperature = 560;
        assert(ui_poll(wall) && !sends && v640_ui.wait_release && !stops);
        thermal_ready = screen_on = true;
        temperature = 559;
        assert(ui_poll(wall) && !sends);
        assert(ui_poll(0) && !v640_ui.wait_release);
        ui_step(true, 2);
        temperature = 579;
        ui_step(true, 3);
        if (i == 0) temperature = 580;
        if (i == 1) screen_on = false;
        if (i == 2) wall = v640_ui.began + 2000000;
        ui_step(true, 2);
        temperature = 400;
        screen_on = true;
        ui_step(true, 1);
        assert(v640_ui.wait_release && ui_poll(wall) && sends == 4);
        assert(ui_poll(0) && !v640_ui.wait_release);
        ui_cycle();
    }
}

static void test_ui_errors(void)
{
    ui_setup();
    v640_bw_accepted = false;
    assert(!probe() && !sends);
    v640_bw_accepted = true;
    lease_ok = false;
    assert(!probe() && !sends);
    lease_ok = true;
    report.gpu_gx.echo[2] ^= 1;
    assert(!probe() && !sends);

    for (unsigned i = 0; i < 7; ++i) {
        ui_setup();
        ui_step(true, 2);
        switch (i) {
        case 0: lease_ok = false; break;
        case 1: thermal_ready = false; break;
        case 2: temperature = 700; break;
        case 3: rptr = RING_WORDS; break;
        case 4: wptr = RING_WORDS; break;
        case 5: v640_io_failed = true; break;
        case 6: v640_bw_accepted = false; break;
        }
        assert(!ui_poll(wall) && sends == 1 && stops == 1);
        assert(v640_dcvs.failed && a640_native_runtime_faulted);
    }

    /* Failure on ascent or descent must never commit a guessed clock or retry. */
    for (int f = BAD_ACK; f <= WRONG_CLOCK; ++f) {
        for (unsigned at = 1; at <= SWEEP_STEPS; ++at) {
            ui_setup();
            fault = f;
            fault_at = at;
            for (unsigned i = 0; i + 1 < at; ++i)
                ui_step(i < 4, sweep_rows[i]);
            uint32_t previous = core_khz;
            assert(!ui_poll(at <= 4 ? wall : 0) && sends == at && stops == 1);
            assert(v640_dcvs.failed && a640_native_runtime_faulted && core_khz == previous);
            assert(!ui_poll(wall) && sends == at && stops == 1);
        }
    }
}

int main(void)
{
    test_probe();
    test_sweep();
    test_policy();
    test_runtime();
    test_ui_budget();
    test_ui_locks();
    test_ui_limits();
    test_ui_errors();
    puts("A640 interactive 511 cycles, HFI budget, locks, thermal limits and fault paths passed");
    puts("A640 HFI, 257-585 MHz boot sweep, 6/32 DCVS pairs and failure paths passed");
    return 0;
}
