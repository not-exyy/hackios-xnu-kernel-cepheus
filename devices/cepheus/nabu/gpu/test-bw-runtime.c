/* Host only. clang -std=c11 -O2 -Wall -Wextra -Werror test-bw-runtime.c -o /tmp/test-bw-runtime
 * A fresh subprocess models a new boot for each policy scenario because
 * v640_bw_tick keeps the fence, attempt count and direction in static storage. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef NDEBUG
#error "These tests require assertions"
#endif
#ifndef bzero
#define bzero(p, n) memset((p), 0, (n))
#endif
enum { V640_CP_RPTR = 0x02c02018, V640_CP_WPTR = 0x02c0201c, CB = 0x02ca9000 };
struct a640_vayu_clock_io {
	uint32_t (*read)(uint32_t);
	void (*write)(uint32_t, uint32_t);
	void (*delay)(unsigned);
};
struct v640_smmu_report { struct { uint32_t completed; } gpu_cp; };
static struct v640_smmu_report report;
static struct {
	uint32_t seq, level;
	uint64_t window, busy, peak;
	bool ready, failed, loaded;
} v640_dcvs;
static const uint32_t v640_bw_hz[] = { 0, 257000000, 345000000, 427000000, 499200000, 585000000 };
static bool v640_bw_accepted, v640_blit_verified, v640_io_failed, a640_native_runtime_faulted;
static uint32_t rp, wp, gpu_timed, core_khz;
static uint64_t clock_us, a640_cp_load;
static unsigned votes[32], blits[3], measured[16], nv, nb, nm, checks, stops;
static unsigned reject_vote, reject_blit, reject_check, bad_readback;
static int32_t temperature, frequency_error;
static unsigned warm_sample;
static uint64_t now_us(void) { return clock_us; }
static void darwin_loader_request_stop(void) { ++stops; }
static uint32_t v640_rx_read(uint32_t addr)
{
	assert(addr == V640_CP_RPTR || addr == V640_CP_WPTR);
	return addr == V640_CP_RPTR ? rp : wp;
}
static void v640_rx_write(uint32_t addr, uint32_t val) { (void)addr; (void)val; assert(0); }
static void v640_rx_delay(unsigned us) { (void)us; assert(0); }
static bool v640_dcvs_check(int32_t *hot)
{
	*hot = checks + 1 == warm_sample ? 580 : temperature;
	return ++checks != reject_check;
}
static uint32_t v640_measure(const struct a640_vayu_clock_io *io, uint32_t mux)
{
	assert(io->read == v640_rx_read && mux == 0x0b && nm < 16);
	measured[nm++] = v640_dcvs.level;
	return v640_bw_hz[v640_dcvs.level] + (nm == bad_readback ? frequency_error : 0);
}
static bool v640_dcvs_vote(uint32_t level, bool runtime)
{
	assert(runtime == v640_dcvs.ready && nv < 32 && rp == wp && rp < 8192);
	assert(level >= 1 && level <= 5 && (level + 1 == v640_dcvs.level || level == v640_dcvs.level + 1));
	votes[nv++] = level;
	if (nv == reject_vote) return false;
	++v640_dcvs.seq;
	v640_dcvs.level = level;
	return true;
}
static bool v640_bw_blits(struct v640_smmu_report *r, uint32_t cb, unsigned row)
{
	assert(r == &report && cb == CB && nb < 3 && !v640_dcvs.ready);
	assert(row == 3 + nb && row == v640_dcvs.level && r->gpu_cp.completed == rp);
	blits[nb++] = row;
	if (nb == reject_blit) return false;
	rp = wp = (r->gpu_cp.completed += 8 * 120);
	return true;
}

static char last_log[256];
#define printf(...) ((void)snprintf(last_log, sizeof(last_log), __VA_ARGS__))
#include "nabu-bw-runtime.h"
#undef printf

static void reset(bool runtime)
{
	memset(&v640_dcvs, 0, sizeof(v640_dcvs));
	v640_dcvs.ready = runtime;
	v640_dcvs.level = 1;
	v640_dcvs.seq = runtime ? 16 : 8;
	v640_dcvs.window = clock_us = 1000000;
	v640_bw_accepted = v640_blit_verified = true;
	v640_io_failed = a640_native_runtime_faulted = false;
	rp = wp = report.gpu_cp.completed = 132;
	core_khz = 257000;
	gpu_timed = 10;
	temperature = 420;
	frequency_error = 10000001;
	reject_vote = reject_blit = reject_check = bad_readback = 0;
	nv = nb = nm = checks = stops = 0;
}

static const unsigned sweep[] = { 2, 3, 4, 5, 4, 3, 2, 1 };
static void boot_tests(void)
{
	reset(false);
	assert(v640_bw_load(&report, CB));
	assert(nv == 8 && !memcmp(votes, sweep, sizeof(sweep)));
	assert(nb == 3 && nm == 3 && !memcmp(blits, sweep + 1, sizeof(blits)));
	assert(!memcmp(measured, blits, sizeof(blits)) && report.gpu_cp.completed == 3012);
	assert(v640_dcvs.level == 1 && v640_dcvs.seq == 16 && !v640_bw_load(&report, CB));
	for (unsigned i = 1; i <= 8; ++i) {
		reset(false);
		reject_vote = i;
		assert(!v640_bw_load(&report, CB) && nv == i && !memcmp(votes, sweep, i * sizeof(*votes)));
	}
	for (unsigned i = 1; i <= 3; ++i) {
		reset(false);
		reject_blit = i;
		assert(!v640_bw_load(&report, CB) && nb == i && nm == i - 1 && nv == i + 1);
		reset(false);
		bad_readback = i;
		assert(!v640_bw_load(&report, CB) && nm == i && nv == i + 1);
	}
	for (unsigned i = 1; i <= 6; ++i) {
		reset(false);
		reject_check = i;
		assert(!v640_bw_load(&report, CB) && checks == i);
	}
	reset(false);
	temperature = 550;
	assert(!v640_bw_load(&report, CB) && nv == 2 && nm == 1);
	reset(false);
	temperature = 549;
	assert(v640_bw_load(&report, CB));
#define BLOCKED(condition) do { reset(false); condition; assert(!v640_bw_load(&report, CB) && !nv); } while (0)
	BLOCKED(v640_bw_accepted = false);
	BLOCKED(v640_blit_verified = false);
	BLOCKED(v640_dcvs.ready = true);
	BLOCKED(v640_dcvs.level = 2);
	BLOCKED(v640_dcvs.seq = 7);
	BLOCKED(v640_io_failed = true);
	BLOCKED(++wp);
	BLOCKED(++report.gpu_cp.completed);
	BLOCKED(rp = wp = report.gpu_cp.completed = 8192);
#undef BLOCKED
}

static bool tick(uint64_t elapsed)
{
	clock_us = v640_dcvs.window + elapsed;
	return v640_bw_tick(clock_us);
}
static void cost(uint64_t ticks)
{
	++gpu_timed;
	v640_dcvs.peak = v640_dcvs.busy = ticks;
}
static void change(uint64_t elapsed, unsigned next, bool keep)
{
	const unsigned n = nv;
	a640_cp_load = 123;
	assert(tick(elapsed) == keep);
	assert(nv == n + 1 && votes[n] == next && v640_dcvs.level == next);
	assert(v640_dcvs.window == clock_us && !v640_dcvs.busy && !v640_dcvs.peak && !a640_cp_load);
	assert(core_khz == v640_bw_hz[next] / 1000 && v640_dcvs.ready == keep);
	assert(!stops && !a640_native_runtime_faulted && !v640_dcvs.failed);
}
static void trigger(void)
{
	cost(86401);
	change(25000, 2, true);
}
static void full_run(void)
{
	gpu_timed = UINT32_MAX - 1; /* A completed fence wraps on the first observation. */
	trigger();
	for (unsigned row = 2; row <= 5; ++row) {
		cost(1000);
		assert(tick(124999) && v640_dcvs.level == row && nm == row - 2);
		change(125000, row == 5 ? 4 : row + 1, true);
		assert(measured[row - 2] == row && nm == row - 1);
	}
	assert(v640_dcvs.loaded);
	for (unsigned row = 3; row; --row) change(25000, row, row != 1);
	assert(nv == 8 && !memcmp(votes, sweep, sizeof(sweep)) && v640_dcvs.seq == 24);
}
static void idle_and_retry(void)
{
	for (unsigned i = 1; i <= 3; ++i) {
		trigger();
		if (i == 1) v640_dcvs.busy = v640_dcvs.peak = 100; /* no new fence */
		if (i == 2) { cost(100); v640_dcvs.busy = 99; }
		if (i == 3) cost(19200001);
		assert(tick(449999) && v640_dcvs.level == 2 && nm == i - 1);
		change(450000, 1, i < 3);
	}
	assert(!v640_dcvs.loaded && !v640_dcvs.ready && nv == 6);
}
static void thresholds(void)
{
	cost(86400);
	assert(tick(99999) && !nv && v640_dcvs.peak == 86400);
	assert(tick(100000) && !nv && !v640_dcvs.peak);
	cost(86401);
	assert(tick(1000001) && !nv && !v640_dcvs.busy);
	cost(86401);
	temperature = 580;
	assert(tick(25000) && !nv && !v640_dcvs.peak);
	temperature = 579;
	cost(86401);
	++wp;
	assert(tick(25000) && !nv && v640_dcvs.peak == 86401);
	rp = wp;
	change(1000000, 2, true);
	cost(100);
	change(125000, 3, true);
	temperature = 580;
	cost(100);
	change(125000, 2, true);
	++wp;
	assert(tick(25000) && v640_dcvs.level == 2);
	rp = wp;
	change(50000, 1, true);
	assert(!v640_dcvs.loaded);
}
static void short_heat_spike(void)
{
	temperature = 579;
	for (unsigned sample = 1; sample <= 3; ++sample) {
		trigger();
		cost(1000);
		warm_sample = checks + sample;
		change(125000, 1, sample != 3);
	}
	assert(!v640_dcvs.loaded);
}
static void stale_window(void)
{
	trigger();
	cost(1000);
	change(1000001, 1, true);
}
static void abort_expected(void)
{
	assert(!tick(125000) && v640_dcvs.failed && a640_native_runtime_faulted && stops == 1);
	assert(core_khz == v640_bw_hz[v640_dcvs.level] / 1000);
}
static void faults(void)
{
	for (unsigned i = 0; i < 7; ++i) {
		reset(true);
		cost(86401);
		switch (i) {
		case 0: v640_bw_accepted = false; break;
		case 1: v640_dcvs.ready = false; break;
		case 2: rp = 8192; break;
		case 3: wp = 8192; break;
		case 4: v640_io_failed = true; break;
		case 5: reject_check = 1; break;
		case 6: v640_dcvs.level = 0; core_khz = 0; break;
		}
		abort_expected();
		assert(!nv);
	}
}
static void failed_readback(void)
{
	trigger();
	cost(1000);
	bad_readback = 1;
	frequency_error = -10000001;
	abort_expected();
	assert(nm == 1 && nv == 1 && v640_dcvs.level == 2);
}
static void rejected_descent(void)
{
	trigger();
	cost(1000);
	change(125000, 3, true);
	temperature = 580;
	reject_vote = 3;
	abort_expected();
	assert(nv == 3 && votes[2] == 2 && v640_dcvs.level == 3);
}
int main(void)
{
	boot_tests();
	void (*const scenarios[])(void) = { full_run, idle_and_retry, thresholds, short_heat_spike, stale_window,
	    faults, failed_readback, rejected_descent };
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(*scenarios); ++i) {
		pid_t child = fork();
		assert(child >= 0);
		if (!child) {
			reset(true);
			scenarios[i]();
			_exit(0);
		}
		int status;
		assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	puts("A640 BW runtime passed: boot blits, busy sweep, idle, thermal, trigger, mismatch and fault handling");
	return 0;
}
