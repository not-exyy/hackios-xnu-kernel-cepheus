/*
 * Keeping the phone from getting hot, for any device of the Qualcomm kind: one driver; what differs
 * between devices is the board's data (board/board.h: thermal { } of arch/arm64/boot/dts/NAME/board.dts, thermal { } and
 * cpufreq { } of its SoC's file), and the arithmetic is board/thermal_core.h (tested on the host:
 * workbench/thermal_test.c, and the driver itself: workbench/thermal_driver_test.c).
 *
 * Every second the SoC's temperature sensors are read (every TSENS controller, every sensor that has a
 * reading: Linux's tsens-v2.c; read only, never written), and from the hottest of them:
 *
 *   - the processors: each group's (EPSS or OSM domain's: board/cpufreq_hw.h) frequency row is held back one row a second while the
 *     hottest is at or above th_trip, given back one row a second at or below th_clear, all the way down
 *     to the group's floor at once at th_critical. Never above the row the group was at when this started
 *     (cpufreq=1 raises them first; without it nothing is ever raised here), never below its floor (the
 *     first row at the profile's floor_mhz: the interface must stay usable);
 *   - the panel's light: hakios_backlight_set_cap(), from full when nothing is held back down to 60%
 *     when everything is (an AMOLED at full white is heat as well), as an iPhone dims when hot.
 *
 * At the run's end the rows are given back, so the loader is not left slow.
 *
 * And every look a line, "tl: h at US hottest TENTHS sensor N limit MHz,... asked MHz,... gpu MHz": the
 * hottest sensor; each group's frequency as the hardware allows it now (EPSS's DOMAIN_STATE, the OSM's current vote: the limit its
 * own LMh, the SoC's limits-management hardware, sets when hot -- below the row asked for when it throttles,
 * whatever this driver does) and as asked (PERF_STATE's row); and the GPU's core clock as the SoC's frequency
 * counter measures it (hakios_adreno_core_mhz(); 0 while the GPU is not up). A frame rate that drops as the
 * phone warms is then told apart from one that is slow by itself (darwin/tools/frames.py shows them per gesture).
 *
 * Boot-args:
 *   thermal=0          off: nothing read
 *   thermal=1          (the default) looking only: a "tl: h" line a look, the hottest reading logged every
 *                      ten seconds, nothing written
 *   thermal=2          held back as above. On Cepheus, limit panel brightness and shorten the touch boost.
 *   th_trip=N th_clear=N th_critical=N   in tenths of a degree (default 700, 620, 950)
 *   th_period_ms=N     how often it looks (default 1000)
 *
 * sysctl hw.thermal: hottest (tenths of a degree), step and most (how far held back, of how far it can
 * be), trip, clear, critical (root may change them while it runs: tuning without a new kernel; each 0 to 125.0 C,
 * and while the three are out of order the last policy that was in order stays in force).
 *
 * A SoC without EPSS whose firmware has SCMI performance domains (SM8845: scmi_perf=2) is held back the
 * same way, a domain's levels standing for the rows, from the highest the firmware allows down to the
 * level the domain was found at.
 *
 * Adding a device: the TSENS controllers ("tsens_tm_physical") and the frequency block ("cpufreq-hw") in its
 * SoC's file, the floors in its board file. GPU frequency is not touched here: the GPU's speed belongs to
 * its GMU (bsd/dev/board/adreno.c, boot-arg adreno_speed); hakios_thermal_step() tells it how far to go.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
#include <kern/thread_call.h>
#endif
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "cpufreq_hw.h"
#include "thermal_core.h"
#include "log.h"

extern void hakios_backlight_set_cap(uint32_t level);
extern bool hakios_backlight_awake(void);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern uint32_t hakios_adreno_core_mhz(void);
extern int hakios_scmi_perf_domain(unsigned domain, uint32_t *found, uint32_t *top);
extern int hakios_scmi_perf_set(unsigned domain, uint32_t level);

#define say hakios_say

/* ---- what differs between devices: the board's data (board/board.h) -------------------------------- */

#define TH_CONTROLLERS          HAKIOS_TSENS_MAX        /* a SoC has up to so many TSENS controllers ... */
#define TH_SENSORS              16              /* ... of up to 16 sensors each */
#define TH_DOMAINS              HAKIOS_CPU_GROUPS       /* the groups of cores, at most (the board says how many) */

#define TSENS_STATUS(sensor)    (0xa0 + 4 * (sensor))
static const struct cpufreq_hw_layout *layout = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_EPSS];  /* (the board's, at the start) */

static const struct hakios_board *this_board;      /* (hakios_board(), looked up once) */
static uint32_t mode = 1;
static struct th_policy policy = { 700, 620, 950 };
/*
 * The policy the thread holds to: the last one that was in order (clear < trip < critical). root may tune the three
 * in any order -- a trip lowered before its clear is, for a moment, under it -- and meanwhile the last good one
 * stays in force rather than a muddle of both.
 */
static struct th_policy in_force = { 700, 620, 950 };
/* No threshold above this, from a boot-arg or from root: the critical step is what keeps a phone that runs away
 * from cooking itself, and a critical of 150 C would be none (silicon's junction limit is about 125 C). */
#define TH_THRESHOLD_MOST       1250
static vm_offset_t tsens[TH_CONTROLLERS], epss[TH_DOMAINS];
static uint32_t top_row[TH_DOMAINS], floor_row[TH_DOMAINS], row_now[TH_DOMAINS];
static unsigned groups;                         /* how many groups of cores the board has */
static bool scmi;                               /* the groups are SCMI performance domains (no EPSS) */
static bool cepheus_cooling;
static volatile int32_t hottest = TH_NONE;
static volatile uint32_t step, most;

#define HAKIOS_MMIO_SYNC
#include "mmio.h"

/* the rows of the board's groups, as text: "8 8 8" */
static const char *
rows_text(const uint32_t *rows, char *text, size_t size)
{
	size_t at = 0;

	text[0] = 0;
	for (unsigned d = 0; d < groups && at < size; d++) {
		at += (size_t)snprintf(text + at, size - at, "%s%u", d ? " " : "", rows[d]);
	}
	return text;
}

/*
 * tenths of a degree as text, "72.0" or "-0.5": the sign said by itself, as the tenths alone would lose it between 0 and -1 C
 * (-5 tenths divided by ten is 0, and "0.5" is warm where -0.5 is a phone left out in the frost)
 */
static const char *
tenths_text(int32_t t, char *text, size_t size)
{
	snprintf(text, size, "%s%d.%d", t < 0 ? "-" : "", t / 10 < 0 ? -(t / 10) : t / 10, t % 10 < 0 ? -(t % 10) : t % 10);
	return text;
}

/*
 * The sensors that have had a reading at some look. One of them silent now (no reading in four tries) is not a sensor
 * that is not wired up: it is one whose temperature is not known this look -- and it may well be the hottest, the one
 * the phone was held back for. Its silence is no reason to give anything back (th_thread).
 */
/* The GX caller and the thermal thread may discover sensors concurrently. */
static bool answered[TH_CONTROLLERS * TH_SENSORS];

/*
 * the hottest reading of every sensor of every controller, and which it is (controller * 16 + sensor); `*silent`: how many
 * of the sensors that answered at an earlier look have no reading now
 */
static int32_t
read_hottest(unsigned *which, unsigned *silent)
{
	int32_t readings[TH_CONTROLLERS * TH_SENSORS], hot;
	unsigned n = 0;

	*silent = 0;

	for (unsigned c = 0; c < TH_CONTROLLERS; c++) {
		for (unsigned s = 0; s < TH_SENSORS; s++) {
			int32_t t = TH_NONE;

			/* a sensor caught between two readings has none for a moment: asked again */
			for (unsigned again = 0; tsens[c] != 0 && again < 4 && t == TH_NONE; again++) {
				t = th_tsens_tenths(rd(tsens[c] + TSENS_STATUS(s)));
			}
			if (t != TH_NONE) {
				__atomic_store_n(&answered[n], true, __ATOMIC_RELAXED);
			} else if (__atomic_load_n(&answered[n], __ATOMIC_RELAXED)) {
				(*silent)++;
			}
			readings[n++] = t;
		}
	}
	hot = th_hottest(readings, n);
	*which = 0;
	for (unsigned i = 0; i < n && hot != TH_NONE; i++) {
		if (readings[i] == hot) {
			*which = i;
			break;
		}
	}
	return hot;
}

/* a row's frequency in a group's table, in MHz */
static uint32_t
row_mhz(unsigned d, uint32_t row)
{
	return cpufreq_hw_khz(rd(epss[d] + cpufreq_hw_row(layout, row))) / 1000;
}

/* the line of this look: the hottest, each group's frequency allowed and asked, the GPU's */
static void
tell_look(int32_t t, unsigned which)
{
	char limits[48] = "", asked[48] = "";
	size_t al = 0, aa = 0;
	uint64_t now_ns;

	for (unsigned d = 0; d < groups && epss[d] != 0; d++) {
		al += (size_t)snprintf(limits + al, sizeof(limits) - al, "%s%u", d ? "," : "", CPUFREQ_HW_XO_KHZ * (rd(epss[d] + layout->limit) & layout->limit_mask) / 1000);
		aa += (size_t)snprintf(asked + aa, sizeof(asked) - aa, "%s%u", d ? "," : "", row_mhz(d, rd(epss[d] + layout->perf_state)));
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	hakios_tl("tl: h at %llu hottest %d sensor %u limit %s asked %s gpu %u\n", now_ns / 1000, t, which,
	    limits[0] ? limits : "-", asked[0] ? asked : "-", hakios_adreno_core_mhz());
}

/* a group's frequency table: its top row and the first row at or above its floor */
static void
read_table(unsigned d)
{
	uint32_t top_khz = 0, last = 0;

	floor_row[d] = UINT32_MAX;
	for (uint32_t row = 0; row < CPUFREQ_HW_ROWS; row++) {
		uint32_t khz = cpufreq_hw_khz(rd(epss[d] + cpufreq_hw_row(layout, row)));

		if (row > 0 && khz <= top_khz) {
			break;                  /* the table ends by repeating its last row */
		}
		top_khz = khz;
		last = row;
		if (floor_row[d] == UINT32_MAX && khz >= this_board->thermal.floor_mhz[d] * 1000) {
			floor_row[d] = row;
		}
	}
	/*
	 * never above where the group is now: this only holds back, it does not raise -- nor past the table's last row,
	 * whatever the register reads (Linux's qcom_cpufreq_get_freq() bounds it the same way); the rows written are between
	 * the floor and this one
	 */
	top_row[d] = row_now[d] = MIN(rd(epss[d] + layout->perf_state), last);
	if (floor_row[d] == UINT32_MAX || floor_row[d] > top_row[d]) {
		floor_row[d] = top_row[d];
	}
}

static void
apply(uint32_t s)
{
	for (unsigned d = 0; d < TH_DOMAINS; d++) {
		uint32_t row = th_row(top_row[d], floor_row[d], s);

		if (d < groups && scmi && row != row_now[d]) {
			if (hakios_scmi_perf_set(d, row) == 0) {
				row_now[d] = row;
			}
		} else if (epss[d] != 0 && row != row_now[d]) {
			wr(epss[d] + layout->perf_state, row);
			row_now[d] = row;
		}
	}
	hakios_backlight_set_cap(th_backlight_cap(s, most, 600));
}

#define PERIOD_MS       1000
static uint32_t period_ms = PERIOD_MS;          /* boot-arg th_period_ms (100 to 10000) */

static int poke;
static bool gx_started, gx_stopped;
static void (*gx_stop)(void);
bool hakios_thermal_gx_preflight(void (*stop)(void));
bool hakios_thermal_gx_sample(int32_t *tenths);
bool hakios_thermal_ui_ready(void);

/* The ordinary thermal worker owns this permission. No early observer,
 * change to panel cooling, or diagnostic stop callback in interactive mode. */
static bool gx_ui_online;

bool
hakios_thermal_ui_ready(void)
{
	return __atomic_load_n(&gx_ui_online, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&gx_stopped, __ATOMIC_ACQUIRE);
}

/* Safety stop for a bounded diagnostic. Observe the same read-only TSENS
 * stream as thermal=1. Never select a frequency row or alter the governor. */
static bool
gx_sample_ok(int32_t t, unsigned silent, bool startup)
{
	unsigned banks = 0;

	for (unsigned c = 0; c < 2; c++) {
		for (unsigned i = 0; i < TH_SENSORS; i++) {
			if (__atomic_load_n(&answered[c * TH_SENSORS + i], __ATOMIC_RELAXED)) {
				banks++;
				break;
			}
		}
	}
	return banks == 2 && !silent && t >= 0 && t < (startup ? 620 : 700);
}

/*
 * Short native GX transitions can finish inside the observer's one-second
 * period. Read both banks now, without changing its cached temperature.
 * Reject any missing previously seen channel. Unwired slots never report
 * valid data. Keep a complete over-limit reading for the caller's log.
 */
bool
hakios_thermal_gx_sample(int32_t *tenths)
{
	int32_t hot = TH_NONE;

	if (!tenths)
		return false;
	*tenths = TH_NONE;
	const bool ui = hakios_thermal_ui_ready();
	if ((!ui && (!gx_stop || !gx_started || mode != 1)) || !tsens[0] || !tsens[1] ||
	    __atomic_load_n(&gx_stopped, __ATOMIC_ACQUIRE))
		return false;
	for (unsigned c = 0; c < 2; c++) {
		bool valid = false;
		for (unsigned s = 0; s < TH_SENSORS; s++) {
			const unsigned n = c * TH_SENSORS + s;
			int32_t t = TH_NONE;

			for (unsigned again = 0; again < 4 && t == TH_NONE; again++) {
				uint32_t status = rd(tsens[c] + TSENS_STATUS(s));
				if (status == UINT32_MAX)
					return false;
				t = th_tsens_tenths(status);
			}
			if (t == TH_NONE) {
				if (__atomic_load_n(&answered[n], __ATOMIC_RELAXED))
					return false;
				continue;
			}
			__atomic_store_n(&answered[n], true, __ATOMIC_RELAXED);
			valid = true;
			if (t > hot)
				hot = t;
		}
		if (!valid)
			return false;
	}
	if (__atomic_load_n(&gx_stopped, __ATOMIC_ACQUIRE) ||
	    (ui && !hakios_thermal_ui_ready()))
		return false;
	*tenths = hot;
	return gx_sample_ok(hot, 0, false);
}

/*
 * Optional cepheus OSM observer. Stock DT /soc/qcom,cpucc supplies the
 * non-contiguous CPU blocks. Do not populate epss[] or expose a governor.
 * Xiaomi clk-cpu-osm.c (192eca8550f9): CORE_DCVS_CTRL, DESIRED and
 * CYCLE_COUNTER_STATUS. The counter is a 32-bit sample, not the desired
 * clock. In shared mode the vendor uses slot zero as the cluster proxy.
 */
struct osm_reader {
	uint32_t phys, cores;
	vm_offset_t base;
	uint32_t control, enable, slots, count, khz[CPUFREQ_HW_ROWS];
};
static struct osm_reader osm_domains[] = {
	{ .phys = 0x18323000, .cores = 4 }, /* Aff1 0..3, including RX2 */
	{ .phys = 0x18325800, .cores = 3 }, /* Aff1 4..6 */
	{ .phys = 0x18327800, .cores = 1 }, /* Aff1 7 */
};
static bool osm_active;

static uint32_t
osm_arg(const char *key, uint32_t fallback)
{
	uint32_t n;
	return PE_parse_boot_argn(key, &n, sizeof(n)) ? n : fallback;
}

static bool
osm_allowed(void)
{
	uint32_t lease = osm_arg("gpu_lease_secs", 0), seconds = osm_arg("loader_return_after", 0);
	return this_board && !strcmp(this_board->name, "cepheus") && !strcmp(this_board->soc, "sm8150") &&
	       (this_board->features & HAKIOS_HAS_GPU_A640) &&
	       !(this_board->features & (HAKIOS_HAS_CPUFREQ_EPSS | HAKIOS_HAS_CPUFREQ_SCMI)) &&
	       !this_board->cpufreq.epss && !groups && !gx_stop && mode == 1 && period_ms == PERIOD_MS &&
	       !osm_arg("cpufreq", 0) && !osm_arg("ddr", 0) && !osm_arg("scmi_perf", 0) &&
	       osm_arg("adreno_native", 0) == 7 && !osm_arg("gpu", 0) &&
	       osm_arg("a640_gx", 257) == 257 && !osm_arg("touchscreen", 0) &&
	       osm_arg("ufs", 0) == 2 && !osm_arg("ufs_native", 1) && !osm_arg("ufs_write", 1) &&
	       !osm_arg("gpu_lease_renew", 0) && lease >= 120 && lease <= 300 &&
	       seconds > 0 && seconds <= lease - 15;
}

static bool
osm_open(unsigned d)
{
	const struct cpufreq_hw_layout *hw = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_OSM];
	struct osm_reader *p = &osm_domains[d];

	p->base = ml_io_map(p->phys, 0x1400);
	if (!p->base)
		return false;
	p->enable = rd(p->base + hw->enable);
	say("osm-ro: d=%u phys=%#x enable=%#x\n", d, p->phys, p->enable);
	if (!(p->enable & 1) || p->enable == UINT32_MAX)
		return false;
	/* Only the two multi-core domains have a vendor CORE_DCVS_CTRL read. */
	p->control = p->cores > 1 ? rd(p->base + 0xbc) : 0;
	if (p->control == UINT32_MAX)
		return false;
	p->slots = (p->control & 1) ? p->cores : 1;
	for (unsigned r = 0; r < CPUFREQ_HW_ROWS; r++) {
		uint32_t raw = rd(p->base + cpufreq_hw_row(hw, r));
		uint32_t khz = cpufreq_hw_khz(raw);

		say("osm-ro: d=%u lut=%u raw=%#x khz=%u cores=%u\n", d, r, raw, khz, CPUFREQ_HW_CORE_COUNT(raw));
		if (raw == UINT32_MAX || !khz || (r && khz < p->khz[r - 1]))
			return false;
		if (r && khz == p->khz[r - 1])
			break;
		p->khz[r] = khz;
		p->count = r + 1;
	}
	say("osm-ro: d=%u ctrl=%#x slots=%u rows=%u\n", d, p->control, p->slots, p->count);
	return p->count > 1;
}

static bool
osm_sample(unsigned d)
{
	const struct cpufreq_hw_layout *hw = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_OSM];
	const struct osm_reader *p = &osm_domains[d];

	if (rd(p->base + hw->enable) != p->enable ||
	    (p->cores > 1 && rd(p->base + 0xbc) != p->control))
		return false;
	for (unsigned i = 0; i < p->slots; i++) {
		uint64_t t0, t1;
		uint32_t row = rd(p->base + hw->perf_state + 4 * i);
		if (row >= p->count) {
			say("osm-ro: d=%u slot=%u invalid requested row=%u\n", d, i, row);
			return false;
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &t0);
		uint32_t cycles = rd(p->base + 0x9c0 + 4 * i);
		absolutetime_to_nanoseconds(mach_absolute_time(), &t1);
		hakios_tl("osm-ro: d=%u slot=%u row=%u requested_khz=%u cycles=%u ns=%llu,%llu\n",
		    d, i, row, p->khz[row], cycles, t0, t1);
	}
	/* Stock DT has LMh endpoints for pwrcl and perfcl only. */
	if (p->cores > 1) {
		uint32_t lmh = rd(p->base + hw->limit);
		hakios_tl("osm-ro: d=%u lmh=%#x limit_khz=%u\n", d, lmh, (lmh & hw->limit_mask) * CPUFREQ_HW_XO_KHZ);
	}
	return true;
}

static void
osm_observe(void)
{
	for (unsigned d = 0; d < sizeof(osm_domains) / sizeof(osm_domains[0]); d++) {
		if ((!osm_domains[d].base && !osm_open(d)) || !osm_sample(d)) {
			say("osm-ro: stopped d=%u\n", d);
			osm_active = false;
			return;
		}
	}
}

/*
 * One bounded diagnostic, separate from osm_ro=1. The stock CPU OSM firmware
 * implements DESIRED slot zero at +0x920. Only pwrcl shares a core with RX2,
 * so never write pwrcl. No OSM setup, voltage, LMh, DDR or governor writes.
 * Known-good LUT words include the repeated terminating row. Source is the
 * Mi 9 OSM read-only capture and the matching Android policy4/policy7 tables.
 */
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
extern bool hakios_loader_stop_requested(void);
extern void hakios_loader_request_stop(void);
extern uint64_t hakios_loader_return_deadline(void);
void hakios_thermal_osm_restore(void);
void hakios_thermal_ui_touch(bool down, bool physical);
static bool osm_test, osm_ui;
static uint64_t osm_finish;
static uint32_t osm_busy, osm_cancel, osm_held;
static const uint32_t osm_profile[2][21] = {
	{ 0x40040025, 0x4004012b, 0x40040231, 0x40040337, 0x4004043d, 0x40040543,
	  0x40040649, 0x4004074e, 0x40040854, 0x40040959, 0x40040a5e, 0x40040b64,
	  0x40040c69, 0x40040d6f, 0x40040e74, 0x40040f79, 0x4004107e, 0x4004117e },
	{ 0x4004002b, 0x40040131, 0x40040237, 0x4004033d, 0x40040443, 0x40040549,
	  0x4004064e, 0x40040754, 0x40040859, 0x4004095e, 0x40040a64, 0x40040b69,
	  0x40040c6f, 0x40040d74, 0x40040e79, 0x40040f7e, 0x40041084, 0x4004118a,
	  0x4004128f, 0x40041394, 0x40041494 }
};
static const uint32_t osm_target[2] = { 7, 6 };

static bool
osm_matches(unsigned i)
{
	const struct osm_reader *p = &osm_domains[i + 1];

	return p->base && p->phys == (i ? 0x18327800u : 0x18325800u) &&
	       rd(p->base) == 3 && (i || rd(p->base + 0xbc) == 0);
}

/* No sleeping locks. A reset on another CPU permanently cancels the sole
 * commit and waits briefly for its interrupt-masked pair of writes. A panic
 * can have frozen that CPU. Its recorded intent still permits restoration.
 * Never overwrite a foreign row or write on a changed control route. */
static bool
osm_restore_rows(void)
{
	bool ok = true;
	for (unsigned n = 0; n < 100000 && __atomic_load_n(&osm_busy, __ATOMIC_SEQ_CST); n++) {}
	for (unsigned n = 2; n > 0; n--) {
		unsigned i = n - 1;
		uint32_t bit = 1u << i;
		if (!(__atomic_load_n(&osm_held, __ATOMIC_ACQUIRE) & bit))
			continue;
		if (!osm_matches(i)) {
			say("osm-test: d=%u restore refused, control changed\n", n);
			ok = false;
			continue;
		}
		vm_offset_t addr = osm_domains[n].base + 0x920;
		uint32_t from = rd(addr);
		if (from == osm_target[i])
			wr(addr, 0);
		uint32_t after = rd(addr);
		say("osm-test: d=%u restore from=%u readback=%u\n", n, from, after);
		if (after || __atomic_load_n(&osm_busy, __ATOMIC_SEQ_CST))
			ok = false;
		else
			__atomic_fetch_and(&osm_held, ~bit, __ATOMIC_RELEASE);
	}
	return ok && !__atomic_load_n(&osm_busy, __ATOMIC_SEQ_CST);
}

static bool
osm_revert(void)
{
	__atomic_store_n(&osm_cancel, 1, __ATOMIC_SEQ_CST);
	return osm_restore_rows();
}

void
hakios_thermal_osm_restore(void)
{
	(void)osm_revert();
}

static bool
osm_safe_to_start(void)
{
	uint64_t end = hakios_loader_return_deadline(), margin, remaining;
	uint64_t now = mach_absolute_time();
	uint32_t seconds = osm_arg("loader_return_after", 0);

	if (!osm_allowed() || osm_arg("osm_ro", 0) || seconds < 45 ||
	    osm_arg("cpus", 0) != 7 || osm_arg("bootcpu", 0) != 7 || osm_arg("buttons", 0) ||
	    osm_arg("return_panic", 0) || osm_arg("adreno_dirty", 0) ||
	    this_board->thermal.tsens[0] != 0xc263000 || this_board->thermal.tsens[1] != 0xc265000 ||
	    this_board->thermal.tsens[2] || hakios_adreno_core_mhz() != 257 || end <= now)
		return false;
	absolutetime_to_nanoseconds(end - now, &remaining);
	if (remaining < 25ULL * NSEC_PER_SEC || remaining > seconds * (uint64_t)NSEC_PER_SEC)
		return false;
	nanoseconds_to_absolutetime(17ULL * NSEC_PER_SEC, &margin);
	osm_finish = end - margin;
	say("osm-test: restore before return, remaining_ms=%llu margin_ms=17000\n", remaining / NSEC_PER_MSEC);
	return true;
}

static bool
osm_fingerprint(void)
{
	const struct cpufreq_hw_layout *hw = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_OSM];

	for (unsigned i = 0; i < 2; i++) {
		const struct osm_reader *p = &osm_domains[i + 1];
		if (!osm_matches(i) || p->enable != 3 || p->control || p->slots != 1 ||
		    p->count != (i ? 20u : 17u) || p->khz[osm_target[i]] != 1497600 ||
		    rd(p->base + 0x920))
			return false;
		for (unsigned row = 0; row <= p->count; row++)
			if (rd(p->base + cpufreq_hw_row(hw, row)) != osm_profile[i][row])
				return false;
	}
	return true;
}

static bool
osm_cancelled(void)
{
	return __atomic_load_n(&osm_cancel, __ATOMIC_SEQ_CST) ||
	       hakios_loader_stop_requested() || mach_absolute_time() >= osm_finish;
}

static bool
osm_commit(void)
{
	bool irq = ml_set_interrupts_enabled(false);
	bool ok = true;

	__atomic_store_n(&osm_busy, 1, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 2; i++) {
		vm_offset_t addr = osm_domains[i + 1].base + 0x920;
		if (osm_cancelled() || !osm_matches(i) || rd(addr)) {
			ok = false;
			break;
		}
		__atomic_fetch_or(&osm_held, 1u << i, __ATOMIC_RELEASE);
		if (osm_cancelled()) {
			ok = false;
			break;
		}
		wr(addr, osm_target[i]);
		if (rd(addr) != osm_target[i] || osm_cancelled()) {
			ok = false;
			break;
		}
	}
	__atomic_store_n(&osm_busy, 0, __ATOMIC_SEQ_CST);
	ml_set_interrupts_enabled(irq);
	return ok && !osm_cancelled();
}

/* Check physical clocks from two vendor OSM counter samples. The maximum
 * measured-table rate is 2841.6 MHz, so a 1250 ms interval cannot wrap twice. */
static bool
osm_rates(bool raised, bool baseline)
{
	static uint32_t prev[2];
	static uint64_t stamp[2];
	uint32_t rates[2] = { 0 };

	for (unsigned i = 0; i < 2; i++) {
		vm_offset_t base = osm_domains[i + 1].base;
		uint32_t expected = raised ? 1497600u : (i ? 825600u : 710400u);
		uint64_t at, done;
		if (!osm_matches(i) || rd(base + 0x920) != (raised ? osm_target[i] : 0u))
			return false;
		absolutetime_to_nanoseconds(mach_absolute_time(), &at);
		uint32_t cycles = rd(base + 0x9c0);
		absolutetime_to_nanoseconds(mach_absolute_time(), &done);
		if (done - at > 100000)
			return false;
		if (!baseline) {
			uint64_t dt = at - stamp[i];
			if (dt < (osm_ui ? 100000000u : 900000000u) || dt > 1250000000)
				return false;
			rates[i] = (uint32_t)((uint64_t)(uint32_t)(cycles - prev[i]) * 1000000 / dt);
			if (rates[i] < expected - 10000 || rates[i] > expected + 10000) {
				say("osm-test: d=%u measured_khz=%u expected=%u\n", i + 1, rates[i], expected);
				return false;
			}
		}
		stamp[i] = at;
		prev[i] = cycles;
	}
	if (!baseline)
		hakios_tl("osm-test: raised=%u counter_khz=%u,%u\n", (unsigned)raised, rates[0], rates[1]);
	return true;
}

static bool
osm_tick(int32_t hot, unsigned silent)
{
	static enum { START, OBSERVED, RAISED, RESTORED } phase;
	bool active = phase == RAISED;

	if (!osm_active || !gx_sample_ok(hot, silent, phase < RAISED) || hot >= 690 ||
	    hakios_loader_stop_requested() || (phase != RESTORED && __atomic_load_n(&osm_cancel, __ATOMIC_ACQUIRE)))
		return false;
	if (phase <= RAISED && (rd(osm_domains[1].base + 0x704) & 0x3ff) != 156)
		return false;
	if (active && mach_absolute_time() >= osm_finish) {
		if (!osm_revert() || !osm_rates(false, true))
			return false;
		say("osm-test: restored 0,0 before loader deadline\n");
		phase = RESTORED;
		return true;
	}
	if (!osm_rates(active, phase == START))
		return false;
	if (phase == START) {
		phase = OBSERVED;
	} else if (phase == OBSERVED) {
		if (!osm_fingerprint() || !osm_commit() || !osm_rates(true, true))
			return false;
		say("osm-test: committed 7,6 readback=7,6 hottest=%d\n", hot);
		phase = RAISED;
	}
	return true;
}

/*
 * Optional touch windows. The thermal thread is the sole committer. Input
 * publishes timestamps only. A separate delayed call is a hard expiry guard
 * if the worker fails to drop the votes on time. Never use idle frame hints.
 */
static uint32_t ui_source;   /* 1: driver only, 2: synthetic read-only run */
static uint64_t ui_down, ui_touch, ui_guard;
static thread_call_t ui_timer;
static uint64_t ui_seen, ui_last_sample, ui_measured, ui_cool_since, ui_begin;
static bool ui_raised, ui_cooling, ui_measured_once, ui_cold_ready;
static uint32_t ui_sleep;

void
hakios_thermal_ui_touch(bool down, bool physical)
{
	if (__atomic_load_n(&ui_source, __ATOMIC_ACQUIRE) != (physical ? 1u : 2u))
		return;
	uint64_t now = mach_absolute_time();
	__atomic_store_n(&ui_touch, now, __ATOMIC_RELEASE);
	if (down) {
		__atomic_store_n(&ui_down, now, __ATOMIC_RELEASE);
		thread_wakeup(&poke);
	}
}

static void
osm_ui_timeout(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	uint64_t end = __atomic_load_n(&ui_guard, __ATOMIC_ACQUIRE);
	if (end && mach_absolute_time() >= end &&
	    __atomic_compare_exchange_n(&ui_guard, &end, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		bool ok = osm_revert();
		say("osm-ui: guard expired restored=%u\n", (unsigned)ok);
	}
}

static bool
osm_ui_allowed(bool ro)
{
	uint32_t expected = ro ? 0u : 1u;
	return this_board && !strcmp(this_board->name, "cepheus") && !strcmp(this_board->soc, "sm8150") &&
	       (this_board->features & HAKIOS_HAS_GPU_A640) &&
	       !(this_board->features & (HAKIOS_HAS_CPUFREQ_EPSS | HAKIOS_HAS_CPUFREQ_SCMI)) &&
	       !this_board->cpufreq.epss && !groups && !gx_stop && (mode == 1 || cepheus_cooling) && period_ms == PERIOD_MS &&
	       this_board->thermal.tsens[0] == 0xc263000 && this_board->thermal.tsens[1] == 0xc265000 &&
	       !this_board->thermal.tsens[2] && !osm_arg("osm_test", 0) && !osm_arg("osm_ro", 0) &&
	       osm_arg("osm_ui_ro", 0) == (uint32_t)ro && !osm_arg("cpufreq", 0) && !osm_arg("ddr", 0) &&
	       !osm_arg("scmi_perf", 0) && !osm_arg("gpu", 0) && osm_arg("metal", 0) == 1 &&
	       osm_arg("cpus", 0) == 7 && osm_arg("bootcpu", 0) == 7 && osm_arg("adreno_native", 0) == 7 &&
	       osm_arg("a640_gx", 257) == 257 && hakios_adreno_core_mhz() == 257 &&
	       !osm_arg("loader_return_after", 1) && !hakios_loader_return_deadline() &&
	       osm_arg("gpu_lease_renew", 0) == 1 && osm_arg("gpu_lease_secs", 0) == 300 &&
	       !osm_arg("return_panic", 0) && !osm_arg("adreno_dirty", 0) &&
	       osm_arg("touchscreen", 2) == expected && osm_arg("buttons", 2) == expected &&
	       osm_arg("ufs", 0) == 2 && !osm_arg("ufs_native", 1) && osm_arg("ufs_write", 2) == expected &&
	       osm_arg("var_store", 0) == 1 && (ro || (!osm_arg("ufs_var_native", 1) &&
	       this_board->storage.write_first == 2097152 && this_board->storage.write_end == 3145728));
}

static uint64_t
osm_ui_ms(uint32_t ms)
{
	uint64_t ticks;
	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &ticks);
	return ticks;
}

/* Transient release leaves STOP sticky: only the shutdown/fault path can
 * set it, and there is no code to clear it. A new DOWN is always required. */
static bool
osm_ui_idle(const char *reason)
{
	bool ok = osm_restore_rows();
	__atomic_store_n(&ui_guard, 0, __ATOMIC_RELEASE);
	say("osm-ui: idle reason=%s restored=%u\n", reason, (unsigned)ok);
	ui_raised = false;
	ui_measured_once = false;
	ui_seen = __atomic_load_n(&ui_down, __ATOMIC_ACQUIRE);
	ui_measured = mach_absolute_time();
	return ok && osm_rates(false, true);
}

static bool
osm_ui_tick(int32_t hot, unsigned silent)
{
	uint64_t down = __atomic_load_n(&ui_down, __ATOMIC_ACQUIRE);
	uint64_t last = __atomic_load_n(&ui_touch, __ATOMIC_ACQUIRE);
	uint64_t now = mach_absolute_time();
	bool first = !ui_last_sample;
	const uint32_t tail_ms = cepheus_cooling ? 650 : 1800;
	/* Dimming can start well before the operating point for short CPU boosts. */
	const int32_t hot_limit = cepheus_cooling ? MIN(in_force.trip + 80, 645) : 690;
	const int32_t cool_limit = cepheus_cooling ? MIN(in_force.clear + 70, 600) : 600;

	ui_sleep = PERIOD_MS;
	if (!osm_active || !gx_sample_ok(0, silent, false) || hot < 0 ||
	    (!first && now - ui_last_sample > osm_ui_ms(1250)) ||
	    hakios_loader_stop_requested() || __atomic_load_n(&osm_cancel, __ATOMIC_ACQUIRE) ||
	    (rd(osm_domains[1].base + 0x704) & 0x3ff) != 156)
		return false;
	ui_last_sample = now;
	if (first && !osm_fingerprint())
		return false;
	if (cepheus_cooling && !hakios_backlight_awake()) {
		ui_seen = down;
		if (ui_raised)
			return osm_ui_idle("display off");
	}
	if (hot >= hot_limit) {
		ui_cooling = true;
		ui_cold_ready = false;
		ui_cool_since = 0;
		if (ui_raised)
			return osm_ui_idle("hot");
	}
	if (ui_raised && (now >= osm_finish || now - last >= osm_ui_ms(tail_ms)))
		return osm_ui_idle("timeout");
	if (first || now - ui_measured >= osm_ui_ms(150)) {
		if (!osm_rates(ui_raised, first))
			return false;
		ui_measured = now;
		ui_measured_once = !first;
	}
	if (ui_cooling) {
		ui_seen = down;
		if (hot >= cool_limit)
			ui_cool_since = 0;
		else if (!ui_cool_since)
			ui_cool_since = now;
		else if (now - ui_cool_since >= osm_ui_ms(10000))
			ui_cooling = false;
		return true;
	}
	/* A verified baseline below 62 C enables subsequent touches up to
	 * the 64.5 C peak observed in the finite 1497.6 MHz test. */
	if (!ui_raised && ui_measured_once && hot < MIN(hot_limit, 620))
		ui_cold_ready = true;
	if (!ui_raised && down != ui_seen) {
		/* A new touch can arrive while the baseline is settling after a restore.
		 * Recheck it at the next counter sample if the touch will still be fresh. */
		const uint64_t fresh = osm_ui_ms(100);
		const uint64_t sample = ui_measured + osm_ui_ms(150);
		if (cepheus_cooling && !ui_measured_once && ui_cold_ready && down <= now &&
		    now < sample && sample <= down + fresh) {
			uint64_t left;
			absolutetime_to_nanoseconds(sample - now, &left);
			ui_sleep = (uint32_t)((left + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC);
			return true;
		}
		ui_seen = down;
		if (!ui_measured_once || !ui_cold_ready || hot > MIN(hot_limit, 645) || now - down > fresh)
			return true;
		if (!osm_fingerprint())
			return false;
		ui_begin = down;
		osm_finish = ui_begin + osm_ui_ms(cepheus_cooling ? 1200 : 2850);
		uint64_t hard = ui_begin + osm_ui_ms(cepheus_cooling ? 1400 : 3000);
		__atomic_store_n(&ui_guard, hard, __ATOMIC_RELEASE);
		thread_call_enter_delayed(ui_timer, hard);
		if (!osm_commit() || !osm_rates(true, true))
			return false;
		ui_measured = mach_absolute_time();
		ui_raised = true;
		say("osm-ui: active 7,6 readback=7,6 hottest=%d\n", hot);
	}
	if (ui_raised) {
		uint64_t end = MIN(osm_finish, last + osm_ui_ms(tail_ms));
		uint64_t left;
		now = mach_absolute_time();
		if (now >= end)
			return osm_ui_idle("timeout");
		absolutetime_to_nanoseconds(end - now, &left);
		ui_sleep = (uint32_t)MAX(1ULL, MIN(200ULL, left / NSEC_PER_MSEC));
	}
	return true;
}

static void
osm_ui_disable(void)
{
	__atomic_store_n(&ui_source, 0, __ATOMIC_RELEASE);
	bool ok = osm_revert();
	__atomic_store_n(&ui_guard, 0, __ATOMIC_RELEASE);
	say("osm-ui: disabled restored=%u\n", (unsigned)ok);
	osm_ui = false;
	osm_active = false;
}
#else
/* Loader return is shared by kernels that have no native A640. */
void hakios_thermal_osm_restore(void);
void hakios_thermal_osm_restore(void) {}
#endif

static bool
gx_ui_enabled(void)
{
	return mode == 2 && cepheus_cooling && !gx_stop && tsens[0] && tsens[1] &&
	    osm_arg("a640_interactive", 0) == 1;
}

static void
gx_ui_observe(int32_t t, unsigned silent)
{
	/* Require a fresh, cool start after a sensor gap or overtemperature.
	 * gx_stopped remains authoritative if quiesce races this publication. */
	const bool ok = gx_sample_ok(t, silent, !hakios_thermal_ui_ready()) &&
	    !__atomic_load_n(&gx_stopped, __ATOMIC_ACQUIRE);
	__atomic_store_n(&gx_ui_online, ok, __ATOMIC_RELEASE);
}

static void
th_thread(__unused void *argument, __unused wait_result_t result)
{
	const bool ui_gx = gx_ui_enabled();
	uint32_t looks = 0, said_step = 0;
	uint64_t panel_next = 0;
	bool held_for_silence = false;          /* (said once each time it begins) */

	for (;;) {
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
		uint64_t prior_down = __atomic_load_n(&ui_down, __ATOMIC_ACQUIRE);
#endif
		unsigned which = 0, silent = 0;
		int32_t t = read_hottest(&which, &silent);

		if (ui_gx)
			gx_ui_observe(t, silent);
		hottest = t;
		tell_look(t, which);
		if (osm_active)
			osm_observe();
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
		if (osm_ui && !osm_ui_tick(t, silent))
			osm_ui_disable();
		if (osm_test && !osm_tick(t, silent)) {
			bool restored = osm_revert();
			say("osm-test: stopping hottest=%d silent=%u restored=%u\n", t, silent, (unsigned)restored);
			hakios_loader_request_stop();
			return;
		}
#endif
		if (gx_stop && !gx_sample_ok(t, silent, false)) {
			__atomic_store_n(&gx_stopped, true, __ATOMIC_RELEASE);
			gx_stop();
			say("thermal: GX diagnostic stop, hottest %d sensor %u silent %u\n", t, which, silent);
			return;
		}
		if (mode >= 2 && (!cepheus_cooling || t >= in_force.critical || mach_absolute_time() >= panel_next)) {
			/*
			 * applied at every look, not only when the step changes: apply() writes only the groups that are not
			 * where the step puts them, so a level the firmware refused (an SCMI channel busy, a call that timed
			 * out) is asked for again at the next look -- a step held at the critical temperature is not lost to
			 * one failed call
			 */
			struct th_policy now = policy;
			uint32_t next;

			if (now.clear < now.trip && now.trip < now.critical) {
				in_force = now;
			}
			next = th_next_step(step, most, t, &in_force);
			/*
			 * nothing given back while a sensor that has answered before is silent: the hottest of the others may be
			 * cool, but the silent one may be the one that was hot -- the processors' own, under them -- and taking the
			 * others' word for it gave the rows back, a step a look, to a phone that was held back because that one was
			 * hot. Held more when another is hot, given back once every sensor that answers answers again.
			 */
			if (silent != 0 && next < step) {
				if (!held_for_silence) {
					say("thermal: %u sensor%s that answered before %s silent: held back %u of %u, nothing given back until "
					    "every one answers again\n", silent, silent == 1 ? "" : "s", silent == 1 ? "is" : "are", step, most);
				}
				held_for_silence = true;
				next = step;
			} else if (silent == 0) {
				held_for_silence = false;
			}
			step = next;
			apply(step);
			if (cepheus_cooling) {
				clock_interval_to_deadline(period_ms, NSEC_PER_MSEC, &panel_next);
			}
			if (step != said_step) {
				char rows[48], degrees[16];

				if (cepheus_cooling) {
					say("thermal: cepheus panel cap=%u hottest=%d\n", th_backlight_cap(step, most, 600), t);
				} else {
					say("thermal: %s C: held back %u of %u (rows %s)\n", tenths_text(t, degrees, sizeof(degrees)),
					    step, most, rows_text(row_now, rows, sizeof(rows)));
				}
				said_step = step;
			}
		}
		if (looks++ % 10 == 0) {
			char degrees[16];

			say("thermal: hottest sensor %s C%s\n", tenths_text(t, degrees, sizeof(degrees)),
			    mode >= 2 ? "" : " (thermal=1: looking only)");
		}
		uint32_t sleep = period_ms;
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
		if (osm_ui)
			sleep = ui_sleep;
#endif
		assert_wait_timeout(&poke, THREAD_UNINT, sleep, NSEC_PER_MSEC);
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
		if (osm_ui && __atomic_load_n(&ui_down, __ATOMIC_ACQUIRE) != prior_down)
			thread_wakeup(&poke);
#endif
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* how far the processors are held back now, 0 to `*of` (for the GPU's driver, should it want to follow) */
uint32_t
hakios_thermal_step(uint32_t *of)
{
	if (of != NULL) {
		*of = most;
	}
	return step;
}

/* ---- sysctl hw.thermal ---------------------------------------------------------------------------- */

SYSCTL_NODE(_hw, OID_AUTO, thermal, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "keeping the phone from getting hot");
SYSCTL_INT(_hw_thermal, OID_AUTO, hottest, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &hottest), 0,
    "the hottest sensor, tenths of a degree");
SYSCTL_UINT(_hw_thermal, OID_AUTO, step, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &step), 0,
    "how far held back");
SYSCTL_UINT(_hw_thermal, OID_AUTO, most, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &most), 0,
    "how far it can be held back");
/* a threshold root sets: 0 to TH_THRESHOLD_MOST, or refused (EINVAL) and left as it was */
static int
sysctl_threshold SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	int32_t value = *(volatile int32_t *)arg1;
	int changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	if (value < 0 || value > TH_THRESHOLD_MOST) {
		return EINVAL;
	}
	*(volatile int32_t *)arg1 = value;
	return 0;
}

SYSCTL_PROC(_hw_thermal, OID_AUTO, trip, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &policy.trip, 0, sysctl_threshold, "I",
    "held back from, tenths of a degree");
SYSCTL_PROC(_hw_thermal, OID_AUTO, clear, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &policy.clear, 0, sysctl_threshold, "I",
    "given back at, tenths of a degree");
SYSCTL_PROC(_hw_thermal, OID_AUTO, critical, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &policy.critical, 0,
    sysctl_threshold, "I", "all the way at once, tenths of a degree");

/* ---- start and end ------------------------------------------------------------------------------- */

void
hakios_thermal_init(void)
{
	thread_t thread;
	int32_t value;
	struct th_policy defaults = { 700, 620, 950 };

	if (gx_started)
		return;
	PE_parse_boot_argn("thermal", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	this_board = hakios_board();
	if (this_board == NULL || this_board->thermal.tsens[0] == 0) {
		say("thermal: this board's file has no thermal { } (arch/arm64/boot/dts/NAME/board.dts): nothing read\n");
		mode = 0;
		return;
	}
	cepheus_cooling = mode == 2 && !strcmp(this_board->name, "cepheus") &&
	    !strcmp(this_board->soc, "sm8150") && !this_board->cpufreq.epss &&
	    this_board->thermal.tsens[0] == 0x0c263000 && this_board->thermal.tsens[1] == 0x0c265000 &&
	    this_board->thermal.tsens[2] == 0 && !gx_stop;
	if (cepheus_cooling) {
		defaults = policy = (struct th_policy){ 540, 480, 680 };
		say("thermal: cepheus panel cap enabled, staged at 90/80/70/60 percent\n");
	} else if (mode >= 2 && this_board->cpufreq.epss == 0) {
		uint32_t found, top;

		/* SCMI: the firmware's levels are the rows, its highest the top, where it was found the floor */
		for (groups = 0; groups < TH_DOMAINS && hakios_scmi_perf_domain(groups, &found, &top); groups++) {
			top_row[groups] = row_now[groups] = top;
			floor_row[groups] = found;
		}
		scmi = groups > 0;
		if (!scmi) {
			say("thermal: this board's SoC file has no cpufreq { } and SCMI gave no levels (scmi_perf=2): looking only\n");
			mode = 1;
		}
	}
	if (PE_parse_boot_argn("th_trip", &value, sizeof(value))) {
		policy.trip = value;
	}
	if (PE_parse_boot_argn("th_clear", &value, sizeof(value))) {
		policy.clear = value;
	}
	if (PE_parse_boot_argn("th_critical", &value, sizeof(value))) {
		policy.critical = value;
	}
	if (PE_parse_boot_argn("th_period_ms", &value, sizeof(value)) && value >= 100 && value <= 10000) {
		period_ms = (uint32_t)value;
	}
	if (policy.clear < 0 || policy.clear >= policy.trip || policy.trip >= policy.critical || policy.critical > TH_THRESHOLD_MOST) {
		say("thermal: 0 <= th_clear < th_trip < th_critical <= %d does not hold (%d, %d, %d): the defaults\n",
		    TH_THRESHOLD_MOST, policy.clear, policy.trip, policy.critical);
		policy = defaults;
	}
	in_force = policy;
	for (unsigned c = 0; c < TH_CONTROLLERS; c++) {
		tsens[c] = this_board->thermal.tsens[c] ? ml_io_map(this_board->thermal.tsens[c], 0x200) : 0;
	}
	most = cepheus_cooling ? 4 : 0;
	if (scmi) {
		for (unsigned d = 0; d < groups; d++) {
			most = top_row[d] - floor_row[d] > most ? top_row[d] - floor_row[d] : most;
		}
	} else {
		groups = hakios_board_cpu_groups();
	}
	/* (looking only, the groups' registers are read and never written: what the hardware allows, in tell_look) */
	layout = cpufreq_hw_layout(this_board);
	for (unsigned d = 0; d < groups && !scmi && this_board->cpufreq.epss != 0; d++) {
		epss[d] = ml_io_map(cpufreq_hw_domain(this_board, d), cpufreq_hw_map_size(this_board));
		read_table(d);
		if ((rd(epss[d] + layout->enable) & 1) == 0) {
			/* (as board/cpufreq.c leaves it, and Linux: looked at; its floor its row, so that row is never written) */
			say("thermal: group %u: the hardware is not in charge of its clock: looked at, never held back\n", d);
			floor_row[d] = top_row[d];
		}
		if (mode >= 2) {
			most = top_row[d] - floor_row[d] > most ? top_row[d] - floor_row[d] : most;
		}
	}
	{
		char tops[48], floors[48];

		say("thermal: %s: trip %d.%d C, clear %d.%d C, critical %d.%d C; the groups at rows %s, floors %s%s\n",
		    this_board->name, policy.trip / 10, policy.trip % 10, policy.clear / 10, policy.clear % 10,
		    policy.critical / 10, policy.critical % 10, rows_text(top_row, tops, sizeof(tops)),
		    rows_text(floor_row, floors, sizeof(floors)), mode >= 2 ? "" : " (thermal=1: looking only)");
	}
	if (gx_stop) {
		unsigned which, silent;
		const int32_t t = read_hottest(&which, &silent);
		const bool ok = gx_sample_ok(t, silent, true);

		say("thermal: GX diagnostic preflight ok=%u hottest %d sensor %u silent %u\n", (unsigned)ok, t, which, silent);
		if (!ok)
			return;
	}
	if (osm_arg("osm_ro", 0) == 1) {
		osm_active = osm_allowed();
		say("osm-ro: profile=%u\n", (unsigned)osm_active);
	}
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
	if (osm_arg("osm_ui", 0) == 1 && !osm_arg("osm_test", 0) && !osm_arg("osm_ro", 0)) {
		bool ro = osm_arg("osm_ui_ro", 0) == 1;
		if (osm_ui_allowed(ro))
			ui_timer = thread_call_allocate(osm_ui_timeout, NULL);
		osm_active = osm_ui = ui_timer != NULL;
		if (osm_ui)
			__atomic_store_n(&ui_source, ro ? 2u : 1u, __ATOMIC_RELEASE);
		say("osm-ui: profile=%u synthetic=%u\n", (unsigned)osm_ui, (unsigned)ro);
	}
	if (osm_arg("osm_test", 0) == 1497 && !osm_arg("osm_ui", 0)) {
		osm_test = osm_safe_to_start();
		osm_active = osm_test;
		say("osm-test: profile=%u\n", (unsigned)osm_test);
	}
#endif
	if (kernel_thread_start(th_thread, NULL, &thread) == KERN_SUCCESS) {
		gx_started = gx_stop != NULL;
		thread_set_thread_name(thread, "thermal");
		thread_deallocate(thread);
	}
}

/* Native initialization normally precedes thermal. Start only this observer
 * early and keep the normal driver's second init from starting it twice. */
bool
hakios_thermal_gx_preflight(void (*stop)(void))
{
	const struct hakios_board *board = hakios_board();
	uint32_t requested = 1, interval = PERIOD_MS;

	PE_parse_boot_argn("thermal", &requested, sizeof(requested));
	PE_parse_boot_argn("th_period_ms", &interval, sizeof(interval));
	if (!board || !stop || gx_stop || this_board || requested != 1 || interval != PERIOD_MS ||
	    board->cpufreq.epss || !board->thermal.tsens[0] || !board->thermal.tsens[1] ||
	    board->thermal.tsens[2])
		return false;
	gx_stop = stop;
	hakios_thermal_init();
	return gx_started;
}

/* At the run's end: the groups back where they were found. */
void
hakios_thermal_quiesce(void)
{
	__atomic_store_n(&gx_stopped, true, __ATOMIC_RELEASE);
	__atomic_store_n(&gx_ui_online, false, __ATOMIC_RELEASE);
#if __has_include("a640-native/native-engine.h") || defined(HAKIOS_OSM_MODEL)
	hakios_thermal_osm_restore();
#endif
	/* SCMI: nothing is asked here -- hakios_scmi_perf_quiesce(), called after this, asks each domain back to the level
	 * it was found at, held back or not */
	if (mode < 2 || step == 0 || scmi || cepheus_cooling) {
		return;
	}
	for (unsigned d = 0; d < TH_DOMAINS; d++) {
		if (epss[d] != 0 && row_now[d] != top_row[d]) {
			wr(epss[d] + layout->perf_state, top_row[d]);
			row_now[d] = top_row[d];
		}
	}
	{
		char rows[48];

		say("thermal: at the run's end: the groups back at rows %s\n", rows_text(top_row, rows, sizeof(rows)));
	}
}
