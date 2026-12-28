/* Xiaomi cepheus, ST FTM5. Probe the inherited controller or start normal touch input.
 * Wiring: cepheus.dts qupv3_se17_i2c_pins, fts@49 and touch_vddio_vreg; register layout:
 * Xiaomi cepheus-p-oss drivers/pinctrl/qcom/pinctrl-sm8150.c. The pins are in two TLMM tiles.
 * Protocol: the I2C_INTERFACE branch of fts_521/fts_lib/ftsHardware.h and ftsIO.c.
 * The opt-in post-MIUI power sequence follows not_exy's HakiOS (APSL 2.0),
 * drivers/input/hakios.stfts.c at 33f78f3421a37f49268319f84d0d0270f4cd4179.
 * Its USB start_sensing sequence is from 6d67bf9d799e681b0bc5e2a79ca09ec673f0397d.
 * Protocol references for ftm5_power_order and ftm5_probe:
 * MiCode/Xiaomi_Kernel_OpenSource cepheus-q-oss (GPL v2), commit
 * 192eca8550f95c2eec58a474793d1d93fc1b3b67, drivers/input/touchscreen/fts_521/
 * fts.c, fts_lib/ftsCore.c, ftsIO.c, ftsSoftware.h and ftsTime.h.
 * Probe ordering and F1 metadata checked against the local cepheus MIUI
 * 4.14.180-perf-g4b73fd3 Image. No Linux updater or firmware is included.
 * ftm5_probe=2 follows the RAM Linux probe on this board (boot ac8216dc,
 * phone-epapr/serial/events.jsonl, bus IDs 1..30). Power references in
 * the same q tree: cepheus-sm8150.dtsi, sm8150-pinctrl.dtsi and
 * drivers/regulator/{fixed,core,rpmh-regulator}.c. Volatile startup only.
 * ftm5_raw uses the q fts_proc.c CMD_DIAGNOSTIC active scan reads,
 * fts_lib/ftsFrame.c getSSFrame3 and ftsCore.c readSysInfo offsets.
 */
#include <libkern/libkern.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <machine/machine_routines.h>
#include <sys/board/input.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"

#define SDA 55
#define SCL 56
#define SDA_REG          (0x03d00000UL + 0x1000UL * SDA)
#define RESET_REG        (0x03900000UL + 0x1000UL * 12)
#define VDDIO_ENABLE_REG (0x03900000UL + 0x1000UL * 84)
#define FTM5_ADDRESS 0x49

/* Map just the pages containing the requested registers. */
struct gpio_mapping {
	vm_offset_t base, reg;
	vm_size_t length;
};

static bool
map_gpio(struct gpio_mapping *map, vm_offset_t phys, vm_size_t length)
{
	vm_offset_t offset = phys & PAGE_MASK;

	map->length = round_page(offset + length);
	map->base = ml_io_map_unmappable(phys - offset, map->length, VM_WIMG_IO);
	if (map->base == 0) {
		return false;
	}
	map->reg = map->base + offset;
	return true;
}

static void
unmap_gpio(struct gpio_mapping *map)
{
	if (map->base != 0) {
		ml_io_unmap(map->base, map->length);
	}
}

/* Only GPIO55 and GPIO56 are ever passed to the bus helpers. */
static vm_offset_t sda_reg;
#define HAKIOS_TLMM (sda_reg - 0x1000UL * SDA)
#include "tlmm.h"
#include "i2c_gpio.h"
#include "ftm5_cepheus_report.h"
#include "cmd_db.h"
#include "spmi.h"

/* The probe-2 diagnostic can omit synchronous console output. Keep every
 * line in the existing bounded loader log, even on failure or teardown.
 * Set once before the native thread starts. Other drivers are unaffected.
 */
static bool fifo_ramlog;
HAKIOS_DEFINE_SAY(!fifo_ramlog && ml_get_interrupts_enabled())

enum bus_result { BUS_OK, BUS_NACK, BUS_CLOCK_TIMEOUT, BUS_ARBITRATION, BUS_BUSY };

/* Only the native worker changes this between transfers. Linux
 * cepheus-q-oss drivers/i2c/algos/i2c-algo-bit.c sclhi() and the Mi9
 * donor's stfts.c both count the high half-period after sensing SCL high.
 * Keep our own stretch budget, SDA transitions and arbitration checks.
 */
static bool scl_wait_high;
static bool linux_bit_phases;

static bool
clock_high(void)
{
	i2c_gpio_line(SCL, true);
	if (scl_wait_high) {
		if (!i2c_gpio_level(SCL)) {
			uint64_t budget, start = mach_absolute_time();
			nanoseconds_to_absolutetime(500 * NSEC_PER_USEC, &budget);
			while (!i2c_gpio_level(SCL)) {
				if (mach_absolute_time() - start >= budget) {
					return false;
				}
			}
		}
		i2c_gpio_half_bit();
		return true;
	}
	for (unsigned i = 0; i < 100; i++) {
		i2c_gpio_half_bit();
		if (i2c_gpio_level(SCL)) {
			return true;
		}
	}
	return false;
}

/* Sample while SCL is high. The caller releases the lines after a timeout or arbitration loss. */
static enum bus_result
clock_bit(bool high, bool transmitting, bool *sample)
{
	i2c_gpio_line(SDA, high);
	if (linux_bit_phases) { spin_us(3); }
	else { i2c_gpio_half_bit(); }
	if (!clock_high()) {
		return BUS_CLOCK_TIMEOUT;
	}
	*sample = i2c_gpio_level(SDA);
	if (transmitting && high && !*sample) {
		return BUS_ARBITRATION;
	}
	i2c_gpio_line(SCL, false);
	if (linux_bit_phases) { spin_us(2); }
	return BUS_OK;
}

static enum bus_result
send_byte(uint8_t value)
{
	bool sample;
	enum bus_result result;
	for (unsigned mask = 0x80; mask; mask >>= 1) {
		result = clock_bit((value & mask) != 0, true, &sample);
		if (result != BUS_OK) {
			return result;
		}
	}
	result = clock_bit(true, false, &sample);
	return result == BUS_OK && sample ? BUS_NACK : result;
}

static enum bus_result
read_byte(uint8_t *value, bool last)
{
	bool sample;
	*value = 0;
	if (linux_bit_phases) {
		/* Linux i2c-algo-bit.c with udelay=5 releases SDA once per
		 * byte, keeps SCL low for 5 us between bits and 2 us before
		 * the ACK phase. Retain the checked SCL rise and open drain.
		 */
		i2c_gpio_line(SDA, true);
		spin_us(3);
		for (unsigned i = 0; i < 8; i++) {
			if (!clock_high()) { return BUS_CLOCK_TIMEOUT; }
			*value = (uint8_t)((*value << 1) | i2c_gpio_level(SDA));
			i2c_gpio_line(SCL, false);
			spin_us(i == 7 ? 2 : 5);
		}
		return clock_bit(last, last, &sample);
	}
	for (unsigned i = 0; i < 8; i++) {
		enum bus_result result = clock_bit(true, false, &sample);
		if (result != BUS_OK) {
			return result;
		}
		*value = (uint8_t)((*value << 1) | sample);
	}
	return clock_bit(last, last, &sample);
}

static enum bus_result
start_address(bool read)
{
	i2c_gpio_line(SDA, true);
	if (linux_bit_phases) { spin_us(3); }
	else { i2c_gpio_half_bit(); }
	if (!clock_high()) {
		return BUS_CLOCK_TIMEOUT;
	}
	if (!i2c_gpio_level(SDA)) {
		return BUS_ARBITRATION;
	}
	i2c_gpio_line(SDA, false);
	i2c_gpio_half_bit();
	i2c_gpio_line(SCL, false);
	if (linux_bit_phases) { spin_us(2); }
	return send_byte((FTM5_ADDRESS << 1) | read);
}

static enum bus_result
transfer(const uint8_t *command, unsigned command_size, uint8_t *data, unsigned size)
{
	enum bus_result result = start_address(false);
	for (unsigned i = 0; result == BUS_OK && i < command_size; i++) {
		result = send_byte(command[i]);
	}
	if (result == BUS_OK && size != 0) {
		result = start_address(true);
	}
	for (unsigned i = 0; result == BUS_OK && i < size; i++) {
		result = read_byte(&data[i], i + 1 == size);
	}
	/* Issue STOP only while we still own the bus. Never send recovery clocks. */
	if (result == BUS_OK || result == BUS_NACK) {
		i2c_gpio_line(SDA, false);
		if (linux_bit_phases) { spin_us(3); }
		else { i2c_gpio_half_bit(); }
		if (!clock_high()) {
			result = BUS_CLOCK_TIMEOUT;
		}
	}
	i2c_gpio_line(SDA, true);
	i2c_gpio_line(SCL, true);
	i2c_gpio_half_bit();
	return result;
}

static enum bus_result
read_identity(uint8_t id[2])
{
	/* Big-endian hardware register address, repeated START, no dummy byte. */
	static const uint8_t command[] = { 0xfa, 0x20, 0, 0, 0 };
	return transfer(command, sizeof(command), id, 2);
}

void
hakios_ftm5_cepheus_probe(void)
{
	const struct hakios_board *board = hakios_board();
	struct gpio_mapping pins = {0}, reset = {0}, vddio = {0};
	struct i2c_gpio bus = { .sda = SDA, .scl = SCL };
	uint8_t id[2] = {0};
	/* Pin register addresses are specific to this board and silicon. */
	if (!hakios_board_has(HAKIOS_HAS_TOUCH_FTM5_CEPHEUS) || strcmp(board->name, "cepheus") ||
	    strcmp(board->soc, "sm8150")) {
		return;
	}
	if (!map_gpio(&pins, SDA_REG, 0x1008) || !map_gpio(&reset, RESET_REG, 8) ||
	    !map_gpio(&vddio, VDDIO_ENABLE_REG, 8)) {
		say("ftm5: pin registers unavailable\n");
		goto done;
	}
	sda_reg = pins.reg;
	uint32_t reset_cfg = rd(reset.reg), reset_io = rd(reset.reg + 4);
	uint32_t enable_cfg = rd(vddio.reg), enable_io = rd(vddio.reg + 4);
	uint32_t sda_cfg = rd(GPIO_CFG(SDA)), scl_cfg = rd(GPIO_CFG(SCL));
	say("ftm5: reset12 cfg=0x%x io=0x%x, vddio84 cfg=0x%x io=0x%x, sda55 cfg=0x%x, scl56 cfg=0x%x\n",
	    reset_cfg, reset_io, enable_cfg, enable_io, sda_cfg, scl_cfg);
	if (!(reset_io & 1) || !(enable_io & 1)) {
		say("ftm5: reset or VDDIO enable low, identity transfer skipped\n");
		goto done;
	}
	/* Leave alternate functions, outputs and externally owned EGPIO pins alone. */
	const uint32_t unavailable = (0xfu << 2) | CFG_OUTPUT | (1u << 11);
	if (((sda_cfg | scl_cfg) & unavailable) || !i2c_gpio_level(SDA) || !i2c_gpio_level(SCL)) {
		say("ftm5: bus pins unavailable or held low, identity transfer skipped\n");
		goto done;
	}
	if (!i2c_gpio_take(&bus)) {
		say("ftm5: bus busy, bus pins restored\n");
		goto done;
	}
	enum bus_result result = read_identity(id);
	i2c_gpio_give_back(&bus);
	if (result == BUS_OK) {
		say("ftm5: chip ID %02x:%02x (%s), bus pins restored\n", id[0], id[1],
		    (id[0] == 0x36 && id[1] == 0x39) ? "FTM5" : "unrecognized");
	} else {
		static const char *const failure[] = { "", "NACK", "SCL timeout", "arbitration lost" };
		say("ftm5: ID read failed: %s, bus pins restored\n", failure[result]);
	}
done:
	sda_reg = 0;
	unmap_gpio(&vddio);
	unmap_gpio(&reset);
	unmap_gpio(&pins);
}

#define IRQ_REG (0x03d00000UL + 0x1000UL * 122)
#define FTM5_FIFO_LIMIT 32
#define FTM5_FIFO_READ 0x86

struct saved_pin {
	struct gpio_mapping map;
	uint32_t config, io;
};

static struct saved_pin enable_pin, reset_pin, irq_pin;
static struct gpio_mapping bus_pins;
static struct i2c_gpio native_bus = { .sda = SDA, .scl = SCL };
static struct ftm5_cepheus_slots slots;
static bool pins_saved, stopping;
static unsigned reports_logged;
/* Allow a longer FIFO trace only in the physical-only GPU benchmark.
 * Status packets also consume FIFO records. Keep the 16-record prefix
 * and all other profiles unchanged. */
static uint32_t
ftm5_ui_trace_limit(uint32_t requested)
{
	uint32_t bench = 0, physical = 0;
	if (requested <= 128) {
		return requested;
	}
	if (PE_parse_boot_argn("a640_bench", &bench, sizeof(bench)) && bench == 1 &&
	    PE_parse_boot_argn("a640_physical", &physical, sizeof(physical)) && physical == 1) {
		return requested > 512 ? 512 : requested;
	}
	return 128;
}

static uint32_t fifo_trace_limit;
static unsigned fifo_trace_early, fifo_trace_late;
static uint64_t fifo_trace_after;
extern uint64_t hakios_bench_fifo_after;
static unsigned fifo_trace_status, fifo_trace_empty;
static uint32_t fifo_poll_ms;
static unsigned fifo_nonempty;
static uint32_t fifo_rearm;
static uint32_t fifo_cycle;
static uint32_t fifo_off_ms;
static uint32_t fifo_power_order;
static uint32_t fifo_sensing;
static uint32_t fifo_probe;
static uint32_t fifo_timing;
static uint32_t fifo_defer_ready;
static uint32_t fifo_pins;
static uint32_t fifo_panel;
static uint32_t fifo_boost;
static uint32_t fifo_pre_power;
static uint32_t fifo_pmic;
static uint32_t fifo_params;
static uint32_t fifo_matrix;
static uint32_t fifo_raw;
static uint32_t fifo_raw_early;
static uint32_t fifo_scl;
static uint32_t fifo_sysinfo;
static bool checking_sensing;
static unsigned sensing_echo, sensing_on_count;
static struct gpio_mapping apps_rsc;
static uint32_t analog_vote; /* enable register needing restoration, or zero */
static bool avdd_was_up;
static vm_offset_t trace_ldo1_observer;
static void restore_boost(bool loader_exit);

/* The ordinary probe uses the same ownership checks and rollback as the
 * diagnostic power cycle, without ever requesting a preliminary OFF.
 */
static bool
managed_supplies(void)
{
	return fifo_cycle == 1 || fifo_probe == 2;
}

static bool
linux_probe_conflict(void)
{
	return fifo_probe == 2 && (fifo_cycle || fifo_sensing || fifo_power_order || fifo_off_ms ||
	    fifo_matrix || (fifo_poll_ms && fifo_poll_ms != 80) || fifo_timing > 1 || fifo_defer_ready > 1 ||
	    fifo_rearm || fifo_params);
}

/* Optional standalone probe timing. Only the native worker accesses this
 * storage. No response bytes, GPIO reads, printf or sleeps in the sampling
 * path. Preserve early IRQ slots even if many empty polls precede them.
 * The id counts attempts, including those omitted after a limit is hit.
 */
enum timing_source { TIME_INIT, TIME_IRQ, TIME_POLL };
enum { TIMED_INIT = 48, TIMED_IRQ = 16, TIMED_POLL = 4 };
struct timed_transfer {
	uint64_t begin, end, sample;
	unsigned id, tx_len, rx_len;
	uint8_t opcode, result, source;
};
static struct {
	struct timed_transfer bus[TIMED_INIT + TIMED_IRQ + TIMED_POLL];
	struct { uint64_t low, high; } reset[4];
	uint64_t worker, sample;
	enum timing_source source;
	unsigned attempts, count, seen[3];
	bool live;
} timing;

static void
record_transfer(uint64_t begin, uint64_t end, uint8_t opcode, unsigned tx, unsigned rx, enum bus_result result)
{
	static const unsigned limits[] = { TIMED_INIT, TIMED_IRQ, TIMED_POLL };
	unsigned id = ++timing.attempts;
	if (timing.seen[timing.source]++ < limits[timing.source]) {
		timing.bus[timing.count++] = (struct timed_transfer){
			begin, end, timing.sample, id, tx, rx, opcode, result, timing.source
		};
	}
}

static void
dump_timing(void)
{
	timing.live = false;
	for (unsigned i = 0; i < 4; i++) {
		if (timing.reset[i].low) {
			say("ftm5: stage=reset id=%u begin_us=%llu end_us=%llu\n", i + 1,
			    (unsigned long long)timing.reset[i].low, (unsigned long long)timing.reset[i].high);
		}
	}
	for (unsigned i = 0; i < timing.count; i++) {
		const struct timed_transfer *t = &timing.bus[i];
		say("ftm5: stage=timing id=%u begin_us=%llu end_us=%llu tx=%02x tx_len=%u rx_len=%u "
		    "result=%d irq_us=%llu poll_us=%llu\n", t->id, (unsigned long long)t->begin,
		    (unsigned long long)t->end, t->opcode, t->tx_len, t->rx_len, t->result,
		    (unsigned long long)(t->source == TIME_IRQ ? t->sample : 0),
		    (unsigned long long)(t->source == TIME_POLL ? t->sample : 0));
	}
	say("ftm5: stage=timing_end worker_us=%llu recorded=%u attempts=%u init=%u irq=%u poll=%u\n",
	    (unsigned long long)timing.worker, timing.count, timing.attempts,
	    timing.seen[TIME_INIT], timing.seen[TIME_IRQ], timing.seen[TIME_POLL]);
}

/* Diagnostic only, owned by native_thread. Keep the 1088-byte reference
 * off the kernel stack. Scans are assembled from asynchronous rows.
 */
enum { MATRIX_TX = 16, MATRIX_RX = 34, MATRIX_ROW_BYTES = 2 * MATRIX_RX };
static struct {
	uint64_t next;
	unsigned base, row, scans;
	int16_t baseline[MATRIX_TX][MATRIX_RX], center[4];
	int minimum, maximum, peak_value;
	unsigned peak_delta, peak_tx, peak_rx;
} matrix;
static struct {
	uint64_t next;
	unsigned tx_base, rx_base, scans;
} self_frame;

/* Paired Linux/XNU diagnostic. Four asynchronous, single-transfer samples
 * per second. Only the native worker sees this cache or owns the bus.
 * The default window ends at +235 s. The early diagnostic moves the
 * existing six-role window forward to observe the opening scan cycles.
 */
enum {
	RAW_ROLES = 4, RAW_BASE_ROLES = 6, RAW_START_US = 20000000, RAW_PERIOD_US = 250000,
	RAW_SLOTS = (235000000 - RAW_START_US) / RAW_PERIOD_US
};
/* ftsCore.c:645-660, ftsFrame.c:281-296. The q CMD_DIAGNOSTIC loop
 * reads RAW, BASELINE, STRENGTH in that order. Mode 1 skips BASELINE.
 */
static const struct raw_field {
	const char *name;
	unsigned offset, size;
} raw_fields[RAW_BASE_ROLES] = {
	{"txraw", 144, 2 * MATRIX_TX}, {"rxraw", 152, 2 * MATRIX_RX},
	{"txbase", 150, 2 * MATRIX_TX}, {"rxbase", 158, 2 * MATRIX_RX},
	{"txstr", 148, 2 * MATRIX_TX}, {"rxstr", 156, 2 * MATRIX_RX}
};

static unsigned
raw_role_count(void)
{
	return fifo_raw == 2 ? RAW_BASE_ROLES : RAW_ROLES;
}

static const struct raw_field *
raw_field_at(unsigned role)
{
	return &raw_fields[fifo_raw != 2 && role >= 2 ? role + 2 : role];
}

static struct {
	uint64_t worker;
	unsigned base[RAW_BASE_ROLES], next, samples;
	bool live, reading;
} raw_frame;

static void
rpmh_delay(uint32_t us)
{
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

#define sleep_us rpmh_delay
#include "rpmh.h"
#undef sleep_us

static const char *
send_avdd(uint32_t address, uint32_t enabled, bool lock)
{
	const char *problem;

	if (lock) {
		hakios_rpmh_lock();
	}
	problem = hakios_rpmh_send_rsc(apps_rsc.reg, 0xd00, &address, &enabled, 1);
	if (lock) {
		hakios_rpmh_unlock();
	}
	if (problem != NULL) {
		say("ftm5: AVDD RPMh: %s\n", problem);
	}
	return problem;
}

static bool
vote_avdd(uint32_t address, uint32_t enabled, bool lock)
{
	const char *problem = send_avdd(address, enabled, lock);
	if (problem && enabled && !avdd_was_up && strcmp(problem, RPMH_SAYS_BUSY) == 0) {
		/* No command was submitted. Do not withdraw a vote owned by firmware. */
		analog_vote = 0;
	}
	return problem == NULL;
}

static uint32_t
avdd_enable_address(void)
{
	struct gpio_mapping pointer = {0};
	uint32_t phys, size, address = 0;

	/* SM8150's qcom,cmd-db node describes two registers, not the database itself. */
	if (!map_gpio(&pointer, 0x0c3f000c, 8)) {
		return 0;
	}
	phys = rd(pointer.reg);
	size = rd(pointer.reg + 4);
	unmap_gpio(&pointer);
	if (phys >= 0x80000000 && (uint64_t)phys + size <= 0xfc000000 &&
	    size >= sizeof(struct cmd_db_header) && size <= 0x100000) {
		vm_offset_t offset = phys & PAGE_MASK;
		vm_size_t length = round_page(offset + size);
		vm_offset_t base = ml_io_map_unmappable(phys - offset, length, VM_WIMG_WCOMB);
		if (base != 0) {
			const struct cmd_db_entry *entry = hakios_cmd_db_find((const struct cmd_db_header *)(base + offset),
			    size, "ldoc1", CMD_DB_VRM, NULL);
			if (entry != NULL) {
				address = entry->address;
			}
			ml_io_unmap(base, length);
		}
	}
	if ((address >> 16 & 0xf) != CMD_DB_VRM || !map_gpio(&apps_rsc, 0x18220000, 0x4000)) {
		say("ftm5: AVDD ldoc1 unavailable (command DB 0x%x size 0x%x, resource 0x%x)\n", phys, size, address);
		return 0;
	}
	/* The board describes ldoc1 as a fixed XOB supply. Only its enable register is used. */
	return address + 4;
}

static bool
enable_avdd(void)
{
	analog_vote = avdd_enable_address();
	if (!analog_vote || !vote_avdd(analog_vote, 1, true)) {
		return false;
	}
	say("ftm5: AVDD ldoc1 enabled\n");
	return true;
}

static bool
save_pin(struct saved_pin *pin, vm_offset_t phys)
{
	if (!map_gpio(&pin->map, phys, 8)) {
		return false;
	}
	pin->config = rd(pin->map.reg);
	pin->io = rd(pin->map.reg + 4);
	/* Do not take an alternate function or a pin assigned to an external GPIO owner. */
	return (pin->config & ((0xfu << 2) | (1u << 11))) == 0;
}

static void
restore_pin(const struct saved_pin *pin)
{
	wr(pin->map.reg + 4, pin->io & 2);
	wr(pin->map.reg, pin->config);
}

static void
restore_cycle_avdd(bool loader_exit)
{
	if (analog_vote) {
		if (!vote_avdd(analog_vote, avdd_was_up, !loader_exit)) {
			/* Retain the address for one more attempt on loader exit. */
			say("ftm5: cycle LDO1 restore to %u failed (loader=%u)\n", avdd_was_up, loader_exit);
			return;
		}
		analog_vote = 0;
		if (avdd_was_up) {
			hakios_wait_ms(15, loader_exit);
		}
	}
}

static void
restore_native(bool loader_exit)
{
	__atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
	if (__atomic_load_n(&pins_saved, __ATOMIC_ACQUIRE)) {
		/* Restore the bus even if a loader return cut off a transfer mid-byte. */
		wr(reset_pin.map.reg + 4, 0);
		if (managed_supplies()) {
			/* The saved input latches may be high. Release both lines before
			 * restoring them, even on an exit in the middle of discharge.
			 */
			gpio_configure(SDA, 0, PULL_NONE, 2, false);
			gpio_configure(SCL, 0, PULL_NONE, 2, false);
			if (avdd_was_up) {
				restore_pin(&enable_pin);
				if (analog_vote && (enable_pin.io & 1)) {
					hakios_wait_ms(5, loader_exit);
				}
			}
			restore_cycle_avdd(loader_exit);
			if (!avdd_was_up) {
				restore_pin(&enable_pin);
			}
		}
		i2c_gpio_give_back(&native_bus);
		restore_pin(&irq_pin);
		restore_pin(&reset_pin);
		if (!managed_supplies()) {
			if (analog_vote != 0) {
				(void)vote_avdd(analog_vote, 0, !loader_exit);
				analog_vote = 0;
			}
			restore_pin(&enable_pin);
		}
		__atomic_store_n(&pins_saved, false, __ATOMIC_RELEASE);
	} else if (loader_exit && managed_supplies()) {
		restore_cycle_avdd(true);
	}
	restore_boost(loader_exit);
}

void
hakios_ftm5_cepheus_quiesce(void)
{
	restore_native(true);
}

static enum bus_result
native_transfer(const uint8_t *command, unsigned command_size, uint8_t *data, unsigned size)
{
	struct i2c_gpio transaction = native_bus;
	uint64_t begin = timing.live ? now_us() : 0;
	enum bus_result result = BUS_BUSY;
	if (i2c_gpio_take(&transaction)) {
		result = transfer(command, command_size, data, size);
		i2c_gpio_give_back(&transaction);
	}
	if (timing.live && !raw_frame.reading) {
		record_transfer(begin, now_us(), command_size ? command[0] : 0, command_size, size, result);
	}
	return result;
}

static void
release_contacts(void)
{
	for (unsigned id = 0; id < FTM5_CONTACTS; id++) {
		if (slots.active & (1u << id)) {
			hakios_touch_post(HAKIOS_TOUCH_UP, id, slots.x[id], slots.y[id]);
		}
	}
	slots.active = 0;
}

static bool
report_event(const uint8_t event[FTM5_REPORT_BYTES])
{
	struct ftm5_cepheus_point point;
	if (event[0]) {
		fifo_nonempty++;
	}
	if (fifo_trace_limit) {
		bool late = mach_absolute_time() >= fifo_trace_after;
		unsigned *count = late ? &fifo_trace_late : &fifo_trace_early;
		unsigned limit = late ? fifo_trace_limit : 16;
		bool status = !slots.gesture_data_pending &&
		    (event[0] == 0x03 || event[0] == 0x43 || event[0] == 0xf3);
		if (status && fifo_trace_status < 32) {
			fifo_trace_status++;
			say("ftm5: status %u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    fifo_trace_status, event[0], event[1], event[2], event[3], event[4], event[5], event[6], event[7]);
		}
		if ((event[0] || slots.gesture_data_pending) && *count < limit) {
			(*count)++;
			say("ftm5: fifo %s %u pending=%u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    late ? "ui" : "early", *count, (unsigned)slots.gesture_data_pending,
			    event[0], event[1], event[2], event[3], event[4], event[5], event[6], event[7]);
		}
	}
	if (ftm5_cepheus_gesture_record(&slots, event)) {
		return true;
	}
	/* Only actual echoes in the first FIFO batch, never an I2C ACK or a
	 * gesture continuation. The ordinary trace also shows later records.
	 */
	if (checking_sensing && event[0] == 0x43 && event[1] == 1) {
		if (event[2] == 0xa2 && event[3] == 2 && event[4] == 1) {
			sensing_echo |= 1;
		} else if (event[2] == 0xa2 && event[3] == 3 && event[4] == 0x20 && !event[5] && !event[6]) {
			/* ftsCore.c checkEcho: only five command bytes fit in an event. */
			sensing_echo |= 8;
		} else if (event[2] == 0xa0 && event[3] == 0 && event[4] <= 1) {
			if (event[4]) {
				sensing_on_count++;
				if (sensing_echo & 2) {
					sensing_echo |= 16;
				}
			}
			sensing_echo |= 2u << event[4];
		}
	}
	if (event[0] == 0) {
		return false;
	}
	if (event[0] == 0x03) {
		if (raw_frame.live) {
			raw_frame.live = false;
			say("ftm5: stage=ss_stop reason=reset samples=%u\n", raw_frame.samples);
		}
		if (matrix.next || self_frame.next) {
			matrix.next = self_frame.next = 0;
			say("ftm5: matrix disabled on controller reset\n");
		}
		release_contacts();
	}
	if (ftm5_cepheus_decode(&slots, event, FTM5_REPORT_BYTES, &point)) {
		hakios_touch_post(point.type, point.id, point.x, point.y);
		if (reports_logged < 24) {
			reports_logged++;
			say("ftm5: contact %u type %u x %u y %u\n", point.id, point.type, point.x, point.y);
		}
	}
	return true;
}

static bool
report_read_failed(enum bus_result result)
{
	/* BUS_BUSY precedes START and NACK precedes response data. A timeout or
	 * lost arbitration can consume an unknown part of the controller FIFO.
	 * Do not interpret another record until a fresh controller start.
	 */
	if (result != BUS_BUSY && result != BUS_NACK) {
		say("ftm5: ambiguous FIFO read (%u); stopping native touch\n", result);
		release_contacts();
		slots.gesture_data_pending = false;
		restore_native(false);
	}
	return false;
}

static bool
read_reports(bool forced)
{
	const uint8_t command = FTM5_FIFO_READ;
	uint8_t events[FTM5_FIFO_LIMIT][FTM5_REPORT_BYTES];

	enum bus_result result = native_transfer(&command, 1, events[0], FTM5_REPORT_BYTES);
	if (result != BUS_OK) {
		return report_read_failed(result);
	}
	if (forced && events[0][0] == 0 && !slots.gesture_data_pending) {
		/* NOEVENT from an IRQ-independent poll does not advertise a valid
		 * remainder. A fresh event may arrive before another transaction.
		 */
		if (fifo_trace_limit && fifo_trace_empty < 2) {
			fifo_trace_empty++;
			say("ftm5: poll empty %u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    fifo_trace_empty, events[0][0], events[0][1], events[0][2], events[0][3],
			    events[0][4], events[0][5], events[0][6], events[0][7]);
		}
		return true;
	}
	unsigned remaining = events[0][7] & 0x1f;
	/* Commit this complete record before the independent remainder read. A
	 * NACK on that read must not lose the gesture continuation state.
	 */
	bool more = report_event(events[0]);
	if (remaining != 0) {
		result = native_transfer(&command, 1, events[1], remaining * FTM5_REPORT_BYTES);
		if (result != BUS_OK) {
			return report_read_failed(result);
		}
	}
	for (unsigned i = 1; more && i <= remaining; i++) {
		more = report_event(events[i]);
	}
	return true;
}

static bool
running(void)
{
	return !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
}

/* Complement the RAM Linux GPIO trace. The native worker owns these slots.
 * Read only the two already mapped words of each pad. The timestamp precedes
 * the first read, so a row is a short sequence, not an atomic snapshot.
 */
enum pin_phase {
	PIN_BEFORE84, PIN_BEFORE_LDO, PIN_SUPPLIES, PIN_GPIO_BUS, PIN_R1_LOW, PIN_R1_HIGH,
	PIN_R4_READY, PIN_SCAN, PIN_IRQ, PIN_LATE, PIN_PHASES
};
enum { PANEL_PINS = 3 };
struct pin_sample {
	uint64_t us;
	uint32_t cfg[5], io[5];
	bool valid;
};
static struct {
	struct pin_sample row[PIN_PHASES];
	struct pin_sample panel_row[PIN_PHASES];
	struct gpio_mapping panel_map[PANEL_PINS];
	bool panel_live;
	bool live;
} pin_trace;

static void
unmap_panel_trace(void)
{
	for (unsigned i = 0; i < PANEL_PINS; i++) {
		unmap_gpio(&pin_trace.panel_map[i]);
		pin_trace.panel_map[i].base = 0;
	}
	pin_trace.panel_live = false;
}

static void
map_panel_trace(void)
{
	/* cepheus Samsung F1P2 RESET6, TE8, and fixed VCI GPIO21.
	 * q pinctrl-sm8150.c locates these in SOUTH, NORTH, and EAST.
	 * The panel owns all three pins. Take observations only.
	 */
	static const vm_offset_t phys[PANEL_PINS] = { 0x03d06000, 0x03908000, 0x03515000 };
	for (unsigned i = 0; i < PANEL_PINS; i++) {
		if (!map_gpio(&pin_trace.panel_map[i], phys[i], 8)) {
			unmap_panel_trace();
			say("ftm5: panel GPIO observation unavailable\n");
			return;
		}
	}
	pin_trace.panel_live = true;
}

static bool
sample_pins(enum pin_phase phase)
{
	struct pin_sample *row = &pin_trace.row[phase];
	if (!pin_trace.live || row->valid) {
		return true;
	}
	if (!running() || !__atomic_load_n(&pins_saved, __ATOMIC_ACQUIRE)) {
		return false;
	}
	const vm_offset_t regs[] = {
		reset_pin.map.reg, enable_pin.map.reg, GPIO_CFG(SDA), GPIO_CFG(SCL), irq_pin.map.reg
	};
	row->us = now_us();
	for (unsigned i = 0; i < 5; i++) {
		if (!running()) { return false; }
		row->cfg[i] = rd(regs[i]);
		row->io[i] = rd(regs[i] + 4);
	}
	if (!running()) { return false; }
	row->valid = true;
	if (pin_trace.panel_live) {
		struct pin_sample *panel = &pin_trace.panel_row[phase];
		panel->us = now_us();
		for (unsigned i = 0; i < PANEL_PINS; i++) {
			vm_offset_t reg = pin_trace.panel_map[i].reg;
			panel->cfg[i] = rd(reg);
			panel->io[i] = rd(reg + 4);
		}
		panel->valid = true;
	}
	return true;
}

static void
dump_pins(void)
{
	static const char *const names[PIN_PHASES] = {
		"before84", "before_ldo", "supplies", "gpio_bus", "r1_low", "r1_high",
		"r4_ready", "scan", "irq", "late"
	};
	char line[256];
	pin_trace.live = false;
	for (unsigned i = 0; i < PIN_PHASES; i++) {
		const struct pin_sample *s = &pin_trace.row[i];
		if (!s->valid) { continue; }
		snprintf(line, sizeof(line),
		    "ftm5: stage=pins phase=%s us=%llu p12=%08x/%08x p84=%08x/%08x "
		    "p55=%08x/%08x p56=%08x/%08x p122=%08x/%08x\n",
		    names[i], (unsigned long long)s->us, s->cfg[0], s->io[0], s->cfg[1], s->io[1],
		    s->cfg[2], s->io[2], s->cfg[3], s->io[3], s->cfg[4], s->io[4]);
		loader_log_line(line);
		const struct pin_sample *panel = &pin_trace.panel_row[i];
		if (panel->valid) {
			snprintf(line, sizeof(line),
			    "ftm5: stage=panel phase=%s us=%llu p6=%08x/%08x p8=%08x/%08x p21=%08x/%08x\n",
			    names[i], (unsigned long long)panel->us, panel->cfg[0], panel->io[0],
			    panel->cfg[1], panel->io[1], panel->cfg[2], panel->io[2]);
			loader_log_line(line);
		}
	}
	if (pin_trace.panel_live) { unmap_panel_trace(); }
}

static bool
cycle_wait(unsigned ms)
{
	if (running()) {
		sleep_ms(ms);
	}
	return running();
}

/* Diagnostic based on the reported 20-30 second full power-off. A longer
 * controller hold also moves its first scan later in system startup.
 */
static unsigned
cycle_hold_ms(uint32_t requested)
{
	return requested >= 300 && requested <= 30000 ? requested : 300;
}

/* PM8150L LDO1, slave 5 peripheral 0x40. Bit 7 of STATUS is the
 * empirical indicator used by the donor, not a voltage measurement.
 */
#define LDO1_PPID 0x540
#define LDO1_STATUS_UP 0x80

/* cepheus-sm8150.dtsi vdd_boost_vreg uses PM8150B GPIO5. Observe
 * the documented GPIO_MV registers without requesting that output.
 */
#define BOOST_GPIO_PPID 0x2c4
#define OTG_GPIO_PPID 0x2cb
#define HAPTIC_PPID 0x3c0
static vm_offset_t boost_gpio_observer;
static struct {
	struct hakios_spmi arb;
	vm_offset_t otg, haptic, write;
	unsigned channel, owned;
	bool pending;
} boost_control;

static vm_offset_t
ldo1_observer(void)
{
	struct hakios_spmi arb = {0};
	vm_offset_t ldo = 0;
	bool observe_boost = fifo_panel && fifo_pmic;
	if (hakios_spmi_map(&arb) && arb.version >= ARB_VERSION_5 && arb.version < ARB_VERSION_7 &&
	    arb.observer && !arb.map) {
		for (unsigned n = 0; n < arb.channels; n++) {
			unsigned ppid = SPMI_ID_OF(hakios_spmi_channel_map(&arb, n));
			if (ppid == LDO1_PPID && !ldo) {
				say("ftm5: cycle LDO1 PPID=540 channel=%u\n", n);
				ldo = hakios_spmi_observer(&arb, n);
			}
			if (observe_boost) {
				if (ppid == BOOST_GPIO_PPID) {
					if (!boost_gpio_observer) { boost_gpio_observer = hakios_spmi_observer(&arb, n); }
					if (hakios_spmi_channel_owner(&arb, n) == arb.system) {
						boost_gpio_observer = hakios_spmi_observer(&arb, n);
						boost_control.channel = n;
						boost_control.owned++;
					}
				} else if (ppid == OTG_GPIO_PPID && !boost_control.otg) {
					boost_control.otg = hakios_spmi_observer(&arb, n);
				} else if (ppid == HAPTIC_PPID && !boost_control.haptic) {
					boost_control.haptic = hakios_spmi_observer(&arb, n);
				}
			}
			if (ldo && !observe_boost) { break; }
		}
		if (observe_boost) { boost_control.arb = arb; }
	}
	if (ldo) { return ldo; }
	say("ftm5: cycle LDO1 observer unavailable (arbiter %#x)\n", arb.version);
	return 0;
}

static bool
ldo1_status(vm_offset_t observer, uint8_t *status)
{
	if (!running()) {
		return false;
	}
	hakios_spmi_lock();
	if (!running()) {
		hakios_spmi_unlock();
		return false;
	}
	const char *problem = hakios_spmi_read(observer, 0x08, status, 1);
	hakios_spmi_unlock();
	if (problem) {
		say("ftm5: cycle LDO1 status unknown: %s\n", problem);
	}
	return !problem && running();
}

/* Optional raw PM8150L LDO1 observations. Register references:
 * MiCode cepheus-q-oss (see above), drivers/spmi/simulator/pm8150l-sim.c
 * 1667..1701 and Linux v6.17 drivers/regulator/qcom_spmi-regulator.c
 * 109,174,191,204,942,1117,1668 (GPL-2.0-only). No read of offset 46.
 * The values are configuration bytes, not measured voltage. The native
 * worker owns these slots. Each observer read takes the shared SPMI lock
 * separately; the timestamps bound the group, not an atomic sample.
 */
enum pmic_phase { PMIC_BEFORE_LDO, PMIC_SUPPLIES, PMIC_LATE, PMIC_PHASES };
struct pmic_sample {
	uint64_t us, end;
	uint8_t bytes[7];
	unsigned valid;
	int rc;
	bool sampled;
};
static struct {
	struct pmic_sample row[PMIC_PHASES];
	struct pmic_sample boost[PMIC_PHASES];
	vm_offset_t observer;
	bool live;
} pmic_trace;

static void
sample_boost(enum pmic_phase phase)
{
	static const struct { uint8_t reg, count, dest; } groups[] = {
		{0x04, 2, 0}, {0x40, 1, 2}, {0x44, 1, 3}, {0x46, 1, 4},
		{0x41, 1, 5}, {0x45, 1, 6}
	};
	struct pmic_sample *row = &pmic_trace.boost[phase];
	row->sampled = true;
	row->us = now_us();
	if (!boost_gpio_observer) { row->rc = -19; }
	for (unsigned i = 0; !row->rc && i < sizeof(groups) / sizeof(*groups); i++) {
		hakios_spmi_lock();
		if (!running()) {
			hakios_spmi_unlock();
			row->rc = -125;
			break;
		}
		const char *problem = hakios_spmi_read(boost_gpio_observer, groups[i].reg,
		    row->bytes + groups[i].dest, groups[i].count);
		hakios_spmi_unlock();
		if (problem) {
			row->rc = -5;
			break;
		}
		row->valid |= 1u << i;
		if (i == 0 && (row->bytes[0] != 0x10 || row->bytes[1] != 0x11)) {
			row->rc = -19;
		}
	}
	row->end = now_us();
}

/* PM8150B GPIO pad layout from the q pinctrl-spmi-gpio driver.
 * The complete control snapshot bounds the intervention to MODE and SRC.
 */
enum {
	BOOST_MODE = 0x40, BOOST_SOURCE = 0x44, GPIO_INPUT = 0, GPIO_OUTPUT = 1,
	GPIO_BIDIRECTIONAL = 2, GPIO_ENABLED = 0x80, GPIO_SOURCE_HIGH = 0x80
};
struct boost_pad {
	uint8_t mode, vin, pull, input, source, out, en;
};
_Static_assert(sizeof(struct boost_pad) == 7, "PMIC GPIO register block");
static struct boost_pad boost_saved;
static unsigned boost_read_dropped;

/* The bus can drop an observer transfer while another execution
 * environment is using it. Retry only that read. A denial, timeout or
 * confirmed unsafe pad state still prevents the boost change.
 */
static const char *
boost_read(vm_offset_t observer, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem;
	for (unsigned attempt = 0; ; attempt++) {
		problem = hakios_spmi_read(observer, reg, bytes, count);
		if (!problem || strcmp(problem, SPMI_SAYS_DROPPED)) { return problem; }
		boost_read_dropped++;
		if (attempt == 2) { return problem; }
		spin_us(25);
	}
}

static bool
read_boost_pad(vm_offset_t observer, uint8_t subtype, struct boost_pad *pad)
{
	uint8_t id[2];
	return observer && !boost_read(observer, 0x04, id, sizeof(id)) &&
	    id[0] == 0x10 && id[1] == subtype &&
	    !boost_read(observer, BOOST_MODE, (uint8_t *)pad, sizeof(*pad));
}

static bool
otg_inactive(struct boost_pad *pad, uint8_t *rt)
{
	if (!read_boost_pad(boost_control.otg, 0x10, pad) || pad->en != GPIO_ENABLED || pad->source != 0) {
		return false;
	}
	if (pad->mode == GPIO_OUTPUT) {
		return (pad->out & 0x30) == 0 && (pad->out & 3) != 0;
	}
	return (pad->mode == GPIO_INPUT || pad->mode == GPIO_BIDIRECTIONAL) &&
	    pad->pull == 4 && !boost_read(boost_control.otg, 0x10, rt, 1) && !(*rt & 1);
}

static bool
haptic_inactive(void)
{
	uint8_t id[2], status;
	return boost_control.haptic && !boost_read(boost_control.haptic, 0x04, id, sizeof(id)) &&
	    id[0] == 0x15 && id[1] == 0x09 &&
	    !boost_read(boost_control.haptic, 0x0a, &status, 1) && !(status & ((1u << 3) | (1u << 1)));
}

static bool
boost_channel_owned(void)
{
	const struct hakios_spmi *arb = &boost_control.arb;
	unsigned n = boost_control.channel;
	return boost_control.owned == 1 && n < arb->channels &&
	    SPMI_ID_OF(hakios_spmi_channel_map(arb, n)) == BOOST_GPIO_PPID &&
	    hakios_spmi_channel_owner(arb, n) == arb->system;
}

/* Access is serialized with the board SPMI clients. The loader return
 * follows the board convention of avoiding locks held by stopped CPUs.
 */
static bool
boost_put(uint8_t reg, uint8_t value)
{
	uint8_t back = 0xff;
	return boost_channel_owned() && !hakios_spmi_write(boost_control.write, reg, value) &&
	    !boost_read(boost_gpio_observer, reg, &back, 1) && back == value;
}

static bool
boost_wiring_unchanged(const struct boost_pad *pad)
{
	return pad->vin == boost_saved.vin && pad->pull == boost_saved.pull &&
	    pad->input == boost_saved.input && pad->out == boost_saved.out && pad->en == boost_saved.en;
}

static void
restore_boost(bool loader_exit)
{
	if (!__atomic_load_n(&boost_control.pending, __ATOMIC_ACQUIRE)) { return; }
	if (!loader_exit) { hakios_spmi_lock(); }
	struct boost_pad pad, otg;
	uint8_t otg_rt;
	bool ok = boost_channel_owned() && otg_inactive(&otg, &otg_rt) && haptic_inactive() &&
	    read_boost_pad(boost_gpio_observer, 0x11, &pad) && boost_wiring_unchanged(&pad) &&
	    ((pad.mode == GPIO_INPUT && pad.source == 0) ||
	     ((pad.mode == GPIO_INPUT || pad.mode == GPIO_BIDIRECTIONAL) && pad.source == GPIO_SOURCE_HIGH));
	if (ok && pad.mode == GPIO_BIDIRECTIONAL) {
		ok = boost_put(BOOST_MODE, GPIO_INPUT);
	}
	if (ok && pad.source == GPIO_SOURCE_HIGH) {
		ok = boost_put(BOOST_SOURCE, 0);
	}
	if (ok) { __atomic_store_n(&boost_control.pending, false, __ATOMIC_RELEASE); }
	if (!loader_exit) { hakios_spmi_unlock(); }
	say("ftm5: stage=boost_restore ok=%u\n", ok);
}

static bool
enable_touch_boost(void)
{
	struct boost_pad pad = {0}, otg = {0};
	uint8_t rt = 0xff, otg_rt = 0xff;
	if (!boost_channel_owned() || (enable_pin.io & 1) || avdd_was_up) {
		say("ftm5: stage=boost_start refused=ownership_or_live_supplies owned=%u\n", boost_control.owned);
		return false;
	}
	boost_control.write = hakios_spmi_map_write(&boost_control.arb, boost_control.channel);
	if (!boost_control.write) { return false; }

	hakios_spmi_lock();
	bool otg_ok = otg_inactive(&otg, &otg_rt);
	bool haptic_ok = haptic_inactive();
	bool pad_ok = read_boost_pad(boost_gpio_observer, 0x11, &pad);
	/* Linux14 on this Mi 9 read VIN=0, OUT_CTL=1 throughout the
	 * working capture. Require the inherited pad to match both bytes.
	 */
	bool eligible = running() && otg_ok && haptic_ok && pad_ok && pad.mode == GPIO_INPUT &&
	    pad.source == 0 && pad.en == GPIO_ENABLED && pad.vin == 0 && pad.pull == 4 && pad.input == 0 &&
	    pad.out == 1 &&
	    !boost_read(boost_gpio_observer, 0x10, &rt, 1) && !(rt & 1);
	bool ok = eligible;
	if (ok) {
		/* Set the normal output latch while the pin is still an input.
		 * Leave VIN, pull, drive and master enable untouched.
		 */
		boost_saved = pad;
		__atomic_store_n(&boost_control.pending, true, __ATOMIC_RELEASE);
		ok = boost_put(BOOST_SOURCE, GPIO_SOURCE_HIGH) && running() &&
		    boost_put(BOOST_MODE, GPIO_BIDIRECTIONAL);
	}
	hakios_spmi_unlock();
	say("ftm5: stage=boost_preflight eligible=%u otg_inactive=%u haptic_inactive=%u "
	    "mode=%02x vin=%02x pull=%02x input=%02x src=%02x out=%02x en=%02x rt=%02x "
	    "otg_mode=%02x otg_src=%02x otg_en=%02x otg_pull=%02x otg_rt=%02x\n",
	    eligible, otg_ok, haptic_ok, pad.mode, pad.vin, pad.pull, pad.input, pad.source, pad.out, pad.en,
	    rt, otg.mode, otg.source, otg.en, otg.pull, otg_rt);
	if (!ok || !cycle_wait(4)) { return false; }
	hakios_spmi_lock();
	bool asserted = running() && boost_channel_owned() && read_boost_pad(boost_gpio_observer, 0x11, &pad) &&
	    boost_wiring_unchanged(&pad) && pad.mode == GPIO_BIDIRECTIONAL && pad.source == GPIO_SOURCE_HIGH &&
	    !boost_read(boost_gpio_observer, 0x10, &rt, 1) && (rt & 1);
	otg_ok = asserted && otg_inactive(&otg, &otg_rt);
	haptic_ok = asserted && haptic_inactive();
	ok = asserted && otg_ok && haptic_ok;
	hakios_spmi_unlock();
	say("ftm5: stage=boost_start driven_high=%u rt=%02x before_gpio84=1 "
	    "asserted=%u otg_inactive=%u haptic_inactive=%u dropped_reads=%u\n",
	    ok, rt, asserted, otg_ok, haptic_ok, boost_read_dropped);
	return ok;
}

/* rc uses the Linux capture convention. Unsupported or failed diagnostics
 * end this row only. Cancellation still stops the enclosing touch path.
 */
static bool
sample_ldo1(enum pmic_phase phase)
{
	static const struct { uint8_t reg, count, dest; } groups[] = {
		{0x04, 2, 0}, {0x08, 1, 2}, {0x40, 2, 3}, {0x45, 1, 5}
	};
	struct pmic_sample *row = &pmic_trace.row[phase];
	if (!running()) { return false; }
	if (!pmic_trace.live || row->sampled) { return true; }
	row->sampled = true;
	row->us = now_us();
	if (!pmic_trace.observer) { row->rc = -19; }
	for (unsigned i = 0; !row->rc && i < sizeof(groups) / sizeof(*groups); i++) {
		if (!running()) { break; }
		hakios_spmi_lock();
		if (!running()) {
			hakios_spmi_unlock();
			break;
		}
		const char *problem = hakios_spmi_read(pmic_trace.observer, groups[i].reg,
		    row->bytes + groups[i].dest, groups[i].count);
		hakios_spmi_unlock();
		if (problem) {
			row->rc = -5;
			break;
		}
		row->valid |= 1u << i;
		if (i == 0 && (row->bytes[0] != 0x04 || row->bytes[1] != 0x71)) {
			row->rc = -19;
		}
	}
	row->end = now_us();
	if (!running()) { row->rc = -125; return false; }
	if (fifo_panel) { sample_boost(phase); }
	return running();
}

static void
dump_ldo1(void)
{
	static const char *const names[PMIC_PHASES] = {"before_ldo", "supplies", "late"};
	char line[224];
	pmic_trace.live = false;
	for (unsigned i = 0; i < PMIC_PHASES; i++) {
		const struct pmic_sample *row = &pmic_trace.row[i];
		if (!row->sampled) { continue; }
		const uint8_t *v = row->bytes;
		snprintf(line, sizeof(line),
		    "ftm5: stage=ldo1 phase=%s us=%llu end_us=%llu rc=%d valid=%u "
		    "type=%02x subtype=%02x status=%02x v0=%02x v1=%02x mode=%02x\n",
		    names[i], (unsigned long long)row->us, (unsigned long long)row->end,
		    row->rc, row->valid, v[0], v[1], v[2], v[3], v[4], v[5]);
		loader_log_line(line);
		const struct pmic_sample *boost = &pmic_trace.boost[i];
		if (boost->sampled) {
			v = boost->bytes;
			snprintf(line, sizeof(line),
			    "ftm5: stage=boost phase=%s us=%llu end_us=%llu rc=%d valid=%u "
			    "type=%02x subtype=%02x mode=%02x src=%02x en=%02x vin=%02x out=%02x\n",
			    names[i], (unsigned long long)boost->us, (unsigned long long)boost->end,
			    boost->rc, boost->valid, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
			loader_log_line(line);
		}
	}
}

static void
trace_supply_state(void)
{
	uint8_t status;
	if (trace_ldo1_observer && ldo1_status(trace_ldo1_observer, &status)) {
		say("ftm5: power status=%02x bit7=%u vddio84=%u reset12=%u irq122=%u rollback_addr=%#x\n",
		    status, (status & LDO1_STATUS_UP) != 0, rd(enable_pin.map.reg + 4) & 1,
		    rd(reset_pin.map.reg + 4) & 1, rd(irq_pin.map.reg + 4) & 1, analog_vote);
	}
}

/* One initial cycle only. Hold open-drain lines low against the external
 * pull-ups during discharge. Use the existing locked RPMh transport and
 * command DB, never the donor's direct TCS or PMIC programming.
 */
static bool
cycle_supplies(vm_offset_t observer, uint32_t address)
{
	uint8_t status;
	unsigned waited = 0;
	if (!running()) {
		return false;
	}
	wr(reset_pin.map.reg + 4, 0);
	wr(reset_pin.map.reg, CFG_OUTPUT | CFG_DRIVE_MA(2) | PULL_NONE);
	gpio_output(SDA, false, PULL_NONE, 2);
	gpio_output(SCL, false, PULL_NONE, 2);
	wr(irq_pin.map.reg, PULL_DOWN | CFG_DRIVE_MA(2));

	/* Prime the enable vote so that RPMh sends the OFF even after a warm
	 * restart. Keep a rollback request while the state can differ from
	 * the inherited one, including during an unacknowledged transfer.
	 */
	analog_vote = avdd_was_up ? 0 : address;
	if (!vote_avdd(address, 1, true) || !cycle_wait(2)) {
		return false;
	}
	analog_vote = address;
	if (!vote_avdd(address, 0, true) || !running()) {
		return false;
	}
	analog_vote = avdd_was_up ? address : 0;
	wr(enable_pin.map.reg + 4, 0);
	wr(enable_pin.map.reg, CFG_OUTPUT | CFG_DRIVE_MA(2) | PULL_NONE);
	for (;;) {
		if (!ldo1_status(observer, &status)) {
			return false;
		}
		if (!(status & LDO1_STATUS_UP) || waited == 500) {
			break;
		}
		if (!cycle_wait(5)) {
			return false;
		}
		waited += 5;
	}
	unsigned io = rd(enable_pin.map.reg + 4) & 1;
	unsigned hold = cycle_hold_ms(fifo_off_ms);
	say("ftm5: cycle OFF status=%02x vddio84=%u waited=%ums requested=%ums\n", status, io, waited, hold);
	if ((status & LDO1_STATUS_UP) || io) {
		return false;
	}
	uint64_t start_us = now_us();
	for (unsigned left = hold; left; ) {
		unsigned step = left > 10 ? 10 : left;
		if (!cycle_wait(step)) {
			return false;
		}
		left -= step;
	}
	unsigned elapsed = (unsigned)((now_us() - start_us) / 1000);
	if (!ldo1_status(observer, &status)) {
		return false;
	}
	io = rd(enable_pin.map.reg + 4) & 1;
	say("ftm5: cycle hold=%ums status=%02x vddio84=%u irq=%u elapsed=%ums ms=%u\n",
	    hold, status, io, rd(irq_pin.map.reg + 4) & 1, elapsed, (unsigned)(now_us() / 1000));
	if ((status & LDO1_STATUS_UP) || io || !running()) {
		return false;
	}
	if (fifo_power_order == 1) {
		/* Xiaomi cepheus-q-oss fts.c, fts_chip_powercycle(). The DT
		 * maps vdd_reg ("avdd") to LDO1 and avdd_reg ("vdd") to
		 * GPIO84. The Linux fixed regulator waits 4 ms on a real
		 * OFF to ON transition, then the FTS helper waits 5 ms.
		 */
		analog_vote = address;
		if (!vote_avdd(address, 1, true) || !cycle_wait(1)) {
			return false;
		}
		wr(enable_pin.map.reg + 4, 2);
		if (!cycle_wait(4 + 5)) {
			return false;
		}
	} else {
		wr(enable_pin.map.reg + 4, 2);
		if (!cycle_wait(5) || !(rd(enable_pin.map.reg + 4) & 1)) {
			say("ftm5: cycle VDDIO startup incomplete\n");
			return false;
		}
		analog_vote = address;
		if (!vote_avdd(address, 1, true) || !cycle_wait(15)) {
			return false;
		}
	}
	if (!ldo1_status(observer, &status)) {
		return false;
	}
	io = rd(enable_pin.map.reg + 4) & 1;
	say("ftm5: cycle ON status=%02x vddio84=%u ms=%u power_order=%u\n",
	    status, io, (unsigned)(now_us() / 1000), fifo_power_order == 1);
	if (!(status & LDO1_STATUS_UP) || !io || !running()) {
		return false;
	}
	analog_vote = avdd_was_up ? 0 : address;
	gpio_configure(SDA, 0, PULL_UP, 2, false);
	gpio_configure(SCL, 0, PULL_UP, 2, false);
	wr(irq_pin.map.reg, CFG_PULL_UP | CFG_DRIVE_MA(8));
	wr(reset_pin.map.reg, CFG_OUTPUT | CFG_PULL_UP | CFG_DRIVE_MA(8));
	return true;
}

enum reset_phase { RESET_CYCLE, RESET_SENSING, RESET_LATE };
static bool reset_and_wait_ready(enum reset_phase phase);

static bool
sensing_profile_enabled(void)
{
	return fifo_cycle == 1 && (fifo_sensing == 1 || fifo_sensing == 2);
}

/* MIUI 4.14.180-perf-g4b73fd3, FTS 5.2.4, normal screen-on probe.
 * The local cepheus Image sends the gesture mask after ON without an
 * intervening wait (fts_mode_handler), then OFF for 50ms and ON again
 * (fts_init_sensing). The final 10ms before FIFO drain is our control.
 */
static bool
miui_sensing_commands(void)
{
	static const uint8_t on[] = {0xa0, 0, 1}, mask[] = {0xa2, 3, 0x20, 0, 0, 1}, off[] = {0xa0, 0, 0};
	static const struct {
		const uint8_t *command;
		unsigned size, wait_ms;
	} steps[] = {
		{on, sizeof(on), 0}, {mask, sizeof(mask), 0}, {off, sizeof(off), 50}, {on, sizeof(on), 10}
	};
	for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		if (!running()) {
			return false;
		}
		enum bus_result result = native_transfer(steps[i].command, steps[i].size, NULL, 0);
		if (result != BUS_OK) {
			say("ftm5: sensing MIUI step=%u result=%u\n", i + 1, result);
			return false;
		}
		if (steps[i].wait_ms && !cycle_wait(steps[i].wait_ms)) {
			return false;
		}
	}
	return running();
}

static unsigned
sysinfo_le16(const uint8_t *p)
{
	return p[0] | (p[1] << 8);
}

/* ftsCore.c readSysInfo(0): the release starts at byte 48, after the
 * 16-byte die ID. Only read through its first eight (external) bytes.
 * The controller may have replaced the reset-loaded block by now.
 * Never request a reload or infer an update policy from this snapshot.
 */
static void
trace_touch_release(void)
{
	const uint8_t command[] = {0xa6, 0, 0};
	uint8_t info[56];
	enum bus_result result = native_transfer(command, sizeof(command), info, sizeof(info));
	if (!running()) {
		return;
	}
	if (result != BUS_OK) {
		say("ftm5: params SysInfo read failed result=%u\n", result);
	} else if (info[0] != 0xa5 || info[1] != 0x01) {
		say("ftm5: params SysInfo invalid header=%02x:%02x\n", info[0], info[1]);
	} else {
		say("ftm5: params SysInfo fw=%04x svn_rev=%04x cfg=%04x cfg_project=%04x cx=%04x "
		    "AFE(cfg/cx/panel)=%02x/%02x/%02x release=%02x %02x %02x %02x %02x %02x %02x %02x\n",
		    sysinfo_le16(info + 16), sysinfo_le16(info + 18), sysinfo_le16(info + 20),
		    sysinfo_le16(info + 22), sysinfo_le16(info + 24),
		    info[28], info[29], info[30], info[48], info[49], info[50], info[51], info[52], info[53], info[54], info[55]);
	}
}

/* Xiaomi cepheus-q-oss fts_521/fts.c, fts_read_touchmode_data()
 * (192eca8550f95c2eec58a474793d1d93fc1b3b67). Each selector returns
 * seven bytes with no dummy. Report controller values once without
 * applying host defaults or sending any settings back.
 */
static void
trace_touch_params(void)
{
	const uint8_t mode[] = {0xc1, 0x05}, grip[] = {0xc1, 0x08};
	uint8_t values[7];

	if (slots.gesture_data_pending) {
		say("ftm5: params skipped, FIFO continuation pending\n");
		return;
	}
	enum bus_result result = native_transfer(mode, sizeof(mode), values, sizeof(values));
	if (result != BUS_OK) {
		say("ftm5: params c1 05 read failed result=%u\n", result);
		return;
	}
	say("ftm5: params c1 05 raw=%02x %02x %02x %02x %02x %02x %02x "
	    "game=%u active=%u up_threshold=%u landlock=%u wgh_min=%u wgh_max=%u wgh_step=%u\n",
	    values[0], values[1], values[2], values[3], values[4], values[5], values[6],
	    values[0], values[1], values[2], values[3], values[4], values[5], values[6]);
	if (!running()) {
		return;
	}
	result = native_transfer(grip, sizeof(grip), values, sizeof(values));
	if (result != BUS_OK) {
		say("ftm5: params c1 08 read failed result=%u\n", result);
		return;
	}
	say("ftm5: params c1 08 grip=%02x %02x %02x %02x %02x %02x %02x\n",
	    values[0], values[1], values[2], values[3], values[4], values[5], values[6]);
	if (running()) {
		trace_touch_release();
	}
}

static bool
stock_probe_enabled(void)
{
	return fifo_probe == 1 && fifo_cycle == 1 && fifo_power_order == 1 && fifo_sensing == 2 && !fifo_rearm;
}

/* Xiaomi cepheus-q-oss ftsCore.c fts_system_reset, pollForEvent and
 * checkEcho. R2..R4 each get one reset. LD2 waits only for the load
 * echo. Read immediately, then wait 2ms even after a match. Retry
 * only an unstarted or NACKed FIFO read, never an ambiguous transfer.
 */
enum probe_phase { PROBE_R2, PROBE_LD2, PROBE_R3, PROBE_R4 };

/* Only the native worker owns this pending line. Keep the READY timestamp
 * even if console output waits behind other early boot messages.
 */
static struct { unsigned record, retries, ms; } deferred_r4;

static bool
probe_wait_event(enum probe_phase phase)
{
	static const char *const names[] = { "R2", "LD2", "R3", "R4" };
	const bool echo = phase == PROBE_LD2;
	const unsigned limit = echo ? 5000 : 50;
	const uint8_t fifo = FTM5_FIFO_READ;
	const uint8_t load_echo[] = { 0x43, 1, 0xa4, 6, 0x70 };
	uint8_t event[FTM5_REPORT_BYTES];
	unsigned retries = 0;

	if (!running()) {
		return false;
	}
	if (!echo) {
		unsigned index = phase == PROBE_R2 ? 1 : (unsigned)phase;
		wr(reset_pin.map.reg + 4, 0);
		if (timing.live) { timing.reset[index].low = now_us(); }
		if (!cycle_wait(10)) {
			return false;
		}
		wr(reset_pin.map.reg + 4, 2);
		if (timing.live) { timing.reset[index].high = now_us(); }
	}
	for (unsigned n = 1; n <= limit; n++) {
		for (unsigned attempt = 1; ; attempt++) {
			if (!running()) {
				return false;
			}
			enum bus_result result = native_transfer(&fifo, 1, event, sizeof(event));
			if (result == BUS_OK) {
				break;
			}
			if (echo || attempt == 3 || (result != BUS_BUSY && result != BUS_NACK)) {
				say("ftm5: probe %s FIFO result=%u attempt=%u\n", names[phase], result, attempt);
				return false;
			}
			retries++;
			if (!cycle_wait(2)) {
				return false;
			}
		}
		if (!cycle_wait(2)) {
			return false;
		}
		if (ftm5_cepheus_gesture_record(&slots, event)) {
			continue;
		}
		/* Reject every F3, including R3 config/CX and R4 CX/panel CRC
		 * errors. No recovery, production initialization or flash path.
		 */
		if (event[0] == 0xf3) {
			say("ftm5: probe %s F3 subtype=%02x record=%u\n", names[phase], event[1], n);
			return false;
		}
		if (echo ? !memcmp(event, load_echo, sizeof(load_echo)) : event[0] == 0x03) {
			if (phase == PROBE_R4 && fifo_probe == 2 && fifo_defer_ready == 1) {
				deferred_r4.record = n;
				deferred_r4.retries = retries;
				deferred_r4.ms = (unsigned)(now_us() / 1000);
				return running();
			}
			say("ftm5: probe %s %s record=%u retries=%u ms=%u\n", names[phase],
			    echo ? "LOAD echo" : "READY", n, retries, (unsigned)(now_us() / 1000));
			return running();
		}
	}
	say("ftm5: probe %s timeout records=%u\n", names[phase], limit);
	return false;
}

/* fts_get_lockdown_info reads record 70 from the controller's NVM
 * into volatile host data. Only issue this fixed LOAD_DATA once.
 * The first byte at offset 20 is the vendor selector in fts_get_config.
 * Do not publish or retain the rest of the record.
 */
static bool
probe_load_vendor(void)
{
	const uint8_t read[] = { 0xa6, 0, 0 }, load[] = { 0xa4, 6, 0x70 };
	uint8_t data[20 + 8];
	if (!running() || native_transfer(read, sizeof(read), data, 4) != BUS_OK) {
		say("ftm5: probe LD0 header unavailable\n");
		return false;
	}
	unsigned before = sysinfo_le16(data + 2);
	if (!running() || native_transfer(load, sizeof(load), NULL, 0) != BUS_OK) {
		say("ftm5: probe LD1 LOAD failed\n");
		return false;
	}
	if (!cycle_wait(10) || !probe_wait_event(PROBE_LD2)) {
		return false;
	}
	if (!running() || native_transfer(read, sizeof(read), data, sizeof(data)) != BUS_OK || !running()) {
		say("ftm5: probe LD3 record unavailable\n");
		return false;
	}
	unsigned after = sysinfo_le16(data + 2);
	if (data[4] == 0x30 || data[4] == 0x32 || after != before + 1) {
		say("ftm5: probe LD3 rejected count=%u->%u\n", before, after);
		return false;
	}
	/* The stock reader does not require a particular signature or ID.
	 * Only advertise a match to the vendor already in the cepheus DT.
	 */
	say("ftm5: probe LD3 count=%u->%u vendor=%s\n", before, after,
	    data[1] == 0x70 && data[20] == 0x48 ? "48" : "hidden");
	return running();
}

/* Only called after the R2 F1 release, AFE and 16x34 shape checks.
 * The following lockdown GET replaces the host buffer at address 0.
 * Keep only the selected non-overlapping SS_TCH addresses from SysInfo.
 */
static bool
raw_addresses(const uint8_t info[208])
{
	for (unsigned i = 0; i < raw_role_count(); i++) {
		const struct raw_field *field = raw_field_at(i);
		unsigned base = sysinfo_le16(info + field->offset);
		unsigned end = base + field->size;
		if (base < 208 || (base & 1) || end > 0x10000) { return false; }
		for (unsigned j = 0; j < i; j++) {
			unsigned other = raw_frame.base[j];
			if (base < other + raw_field_at(j)->size && other < end) { return false; }
		}
		raw_frame.base[i] = base;
	}
	return true;
}

enum { R2_SYSINFO_SIZE = 208, R2_SYSINFO_DIE = 32, R2_SYSINFO_RELEASE = 48 };
static uint8_t r2_sysinfo[R2_SYSINFO_SIZE];
static bool r2_sysinfo_pending;

static void
save_r2_sysinfo(const uint8_t info[R2_SYSINFO_SIZE])
{
	/* Keep the existing response in memory without the die identifier. */
	memcpy(r2_sysinfo, info, R2_SYSINFO_DIE);
	memcpy(r2_sysinfo + R2_SYSINFO_RELEASE, info + R2_SYSINFO_RELEASE,
	    R2_SYSINFO_SIZE - R2_SYSINFO_RELEASE);
	r2_sysinfo_pending = true;
}

static void
dump_r2_sysinfo(void)
{
	static const char digits[] = "0123456789abcdef";
	for (unsigned off = 0; off < sizeof(r2_sysinfo); off += 16) {
		char hex[33];
		for (unsigned i = 0; i < 16; i++) {
			uint8_t byte = r2_sysinfo[off + i];
			hex[2 * i] = digits[byte >> 4];
			hex[2 * i + 1] = digits[byte & 15];
		}
		hex[32] = 0;
		say("ftm5: stage=sysinfo phase=r2 off=%u rawhex=%s\n", off, hex);
	}
	r2_sysinfo_pending = false;
}

/* MIUI 4.14.180-perf-g4b73fd3, successful probe without firmware or
 * panel updates. Our R1 keeps the previous supply cycle, READY and ID2.
 * Check this panel's reset-loaded SysInfo before replacing host data.
 * Out-of-profile metadata is a stop condition, never a request to repair.
 */
static bool
prepare_stock_probe(void)
{
	const uint8_t read[] = { 0xa6, 0, 0 }, crc_command[] = { 0xfa, 0x20, 0, 0, 0x78 };
	const uint8_t release[] = { 0x37, 0xf1, 0, 0, 0, 0, 0, 0 };
	uint8_t info[R2_SYSINFO_SIZE], crc;
	if (fifo_probe != 2) {
		say("ftm5: probe R1 retained cycle READY and ID2\n");
	}
	if (!probe_wait_event(PROBE_R2)) {
		return false;
	}
	if (!running() || native_transfer(read, sizeof(read), info, sizeof(info)) != BUS_OK || !running() ||
	    info[0] != 0xa5 || info[1] != 1) {
		say("ftm5: probe SYS unavailable or invalid header\n");
		return false;
	}
	unsigned fw = sysinfo_le16(info + 16), cfg = sysinfo_le16(info + 20);
	say("ftm5: probe SYS fw=%04x cfg=%04x AFE=%02x/%02x/%02x release=%02x%02x%02x%02x%02x%02x%02x%02x\n",
	    fw, cfg, info[28], info[29], info[30], info[48], info[49], info[50], info[51], info[52], info[53], info[54], info[55]);
	if (fw != 0x0060 || cfg != 0x0037 || info[28] != 3 || info[29] != 3 || info[30] != 3 ||
	    (fifo_probe == 2 && (info[84] != MATRIX_TX || info[85] != MATRIX_RX)) ||
	    memcmp(info + 48, release, sizeof(release))) {
		say("ftm5: probe SYS mismatch, stopping\n");
		return false;
	}
	if (fifo_sysinfo) { save_r2_sysinfo(info); }
	if ((fifo_raw == 1 || fifo_raw == 2) && fifo_probe == 2 && fifo_ramlog) {
		raw_frame.live = raw_addresses(info);
		if (!raw_frame.live) { say("ftm5: stage=ss_stop reason=addresses\n"); }
	}
	if (!probe_load_vendor()) {
		return false;
	}
	if (!running() || native_transfer(crc_command, sizeof(crc_command), &crc, 1) != BUS_OK || !running()) {
		say("ftm5: probe CRC unavailable\n");
		return false;
	}
	say("ftm5: probe CRC register=%02x code_status=%u\n", crc, crc & 3);
	return !(crc & 3) && probe_wait_event(PROBE_R3) && probe_wait_event(PROBE_R4);
}

/* The clean Linux run interleaved C1 reads and two 8-byte IRQ records
 * (IDs 25..28). Keep that wire order in this single worker. Deliver the
 * pair in FIFO order, then leave later records to the usual IRQ loop.
 * No feature programming, extra SysInfo, IER or unconditional polling.
 */
static bool
linux_start_sensing(void)
{
	const uint8_t scan[][3] = { {0xa0, 0, 1}, {0xa0, 0, 0}, {0xa0, 0, 1} };
	const uint8_t selectors[][2] = { {0xc1, 5}, {0xc1, 8} };
	const uint8_t fifo = FTM5_FIFO_READ;
	uint8_t values[2][7], events[2][FTM5_REPORT_BYTES];

	if (pin_trace.live && !sample_pins(PIN_R4_READY)) { return false; }
	for (unsigned i = 0; i < 3; i++) {
		if (!running() || native_transfer(scan[i], sizeof(scan[i]), NULL, 0) != BUS_OK) {
			say("ftm5: Linux scan step %u failed\n", i + 1);
			return false;
		}
		if (i == 1 && !cycle_wait(50)) {
			return false;
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		if (!running() ||
		    native_transfer(selectors[i], sizeof(selectors[i]), values[i], sizeof(values[i])) != BUS_OK ||
		    !running() || native_transfer(&fifo, 1, events[i], sizeof(events[i])) != BUS_OK || !running()) {
			say("ftm5: Linux C1/FIFO pair %u failed\n", i + 1);
			return false;
		}
	}
	if (pin_trace.live && !sample_pins(PIN_SCAN)) { return false; }
	for (unsigned i = 0; i < 2; i++) {
		if (!running()) {
			return false;
		}
		say("ftm5: Linux C1 %02x raw=%02x %02x %02x %02x %02x %02x %02x\n",
		    selectors[i][1], values[i][0], values[i][1], values[i][2], values[i][3],
		    values[i][4], values[i][5], values[i][6]);
		(void)report_event(events[i]);
	}
	return running();
}

/* Match the q SE17 sleep pinctrl between our GPIO transactions.
 * Both lines stay released. The inherited configuration is already saved.
 */
static bool
linux_release_bus(void)
{
	if (!running()) { return false; }
	gpio_configure(SDA, 0, PULL_UP, 2, false);
	if (!running()) { return false; }
	gpio_configure(SCL, 0, PULL_UP, 2, false);
	return running() && (!pin_trace.live || sample_pins(PIN_GPIO_BUS));
}

/* RAM Linux GPIO, boot efdb752c, phone-1/serial/events.jsonl:
 * after84 -> gpio_bus 10150 us, gpio_bus -> before_ldo 301564 us.
 * These are observed boot intervals, not electrical requirements.
 * Both released lines still read low before LDO1 in that trace.
 */
static bool
linux_pre_ldo_wait(void)
{
	uint64_t start = now_us();
	/* Account for scheduler delay. Bound the total requested sleep and
	 * check cancellation at least every 10 ms of requested sleep.
	 */
	for (unsigned left = 301; left;) {
		unsigned step = left > 10 ? 10 : left;
		if (!cycle_wait(step)) { return false; }
		left -= step;
		uint64_t elapsed = (now_us() - start) / 1000;
		if (elapsed >= 301) { break; }
		if (301 - elapsed < left) { left = 301 - (unsigned)elapsed; }
	}
	return running();
}

/* GPIO84 is regulator-boot-on with a 4000 us startup delay. Emulate its
 * prior registration here, then request only the documented XOB enable.
 * The reference's 255 us between get and enable is not an extra delay.
 * Leave RESET and IRQ untouched until supplies are up. The opt-in
 * pre-power profile moves only the existing bus release before LDO1.
 */
static bool
start_linux_probe(vm_offset_t observer, uint32_t address)
{
	uint8_t status;
	if (!running()) {
		return false;
	}
	if (pin_trace.live && !sample_pins(PIN_BEFORE84)) { return false; }
	if (fifo_boost && !enable_touch_boost()) { return false; }
	wr(enable_pin.map.reg + 4, 2);
	wr(enable_pin.map.reg, enable_pin.config | CFG_OUTPUT);
	if (!cycle_wait(fifo_pre_power ? 10 : 4) || !(rd(enable_pin.map.reg + 4) & 1)) {
		say("ftm5: Linux GPIO84 startup failed\n");
		return false;
	}
	if (fifo_pre_power) {
		if (!linux_release_bus() || !linux_pre_ldo_wait()) { return false; }
		if (!(rd(enable_pin.map.reg + 4) & 1)) {
			say("ftm5: Linux GPIO84 low before LDO1\n");
			return false;
		}
	}
	if (pin_trace.live && !sample_pins(PIN_BEFORE_LDO)) { return false; }
	if (pmic_trace.live) {
		pmic_trace.observer = observer;
		if (!sample_ldo1(PMIC_BEFORE_LDO)) { return false; }
	}
	analog_vote = avdd_was_up ? 0 : address;
	if (!vote_avdd(address, 1, true) || !ldo1_status(observer, &status) ||
	    !(status & LDO1_STATUS_UP) || !(rd(enable_pin.map.reg + 4) & 1)) {
		say("ftm5: Linux supply enable failed\n");
		return false;
	}
	if (pin_trace.live && !sample_pins(PIN_SUPPLIES)) { return false; }
	if (pmic_trace.live && !sample_ldo1(PMIC_SUPPLIES)) { return false; }
	say("ftm5: Linux supplies status=%02x GPIO84=1 ms=%u\n", status, (unsigned)(now_us() / 1000));
	if (!running()) {
		return false;
	}
	if (!fifo_pre_power && !linux_release_bus()) { return false; }
	/* q fts_set_gpio precedes the active pinctrl state. Match
	 * msm_gpio_direction_{input,output} in pinctrl-msm.c: change
	 * only OE in the saved, ownership-checked GPIO configurations.
	 * Linux efdb752c R1 low sampled RESET 0x201 and IRQ 0x001.
	 */
	wr(irq_pin.map.reg, irq_pin.config & ~CFG_OUTPUT);
	wr(reset_pin.map.reg + 4, 0);
	wr(reset_pin.map.reg, reset_pin.config | CFG_OUTPUT);
	if (timing.live) { timing.reset[0].low = now_us(); }
	if (pin_trace.live && !sample_pins(PIN_R1_LOW)) { return false; }
	if (!cycle_wait(10)) {
		return false;
	}
	wr(reset_pin.map.reg + 4, 2);
	if (timing.live) { timing.reset[0].high = now_us(); }
	wr(irq_pin.map.reg, CFG_PULL_UP | CFG_DRIVE_MA(8));
	wr(reset_pin.map.reg, CFG_OUTPUT | CFG_PULL_UP | CFG_DRIVE_MA(8));
	if (pin_trace.live && !sample_pins(PIN_R1_HIGH)) { return false; }
	/* R1 release to core init was 713881..713997 us in the trace.
	 * Approximate that high interval without a first FIFO or chip ID.
	 */
	spin_us(116);
	bool started = running() && prepare_stock_probe() && linux_start_sensing();
	if (deferred_r4.record) {
		/* All startup transfers finished or failed. Retain the READY
		 * evidence on either path, including cancellation after R4.
		 */
		say("ftm5: probe R4 READY record=%u retries=%u ms=%u\n",
		    deferred_r4.record, deferred_r4.retries, deferred_r4.ms);
		deferred_r4.record = 0;
		return started && running();
	}
	return started;
}

/* The donor's bring_up() votes ON again even for a responsive chip,
 * then chip_reset() and ID/FW. The stock probe replaces this preparation.
 */
static bool
prepare_donor_sensing(vm_offset_t observer, uint32_t address)
{
	const uint8_t id_command[] = { 0xfa, 0x20, 0, 0, 0 };
	uint8_t status, id[6] = {0};

	/* The original ON is still in effect if this reassertion is busy.
	 * Leave its restoration request alone on every error path.
	 */
	if (!running() || send_avdd(address, 1, true) || !cycle_wait(15) || !ldo1_status(observer, &status)) {
		return false;
	}
	unsigned io = rd(enable_pin.map.reg + 4) & 1;
	say("ftm5: sensing AVDD reasserted status=%02x vddio84=%u\n", status, io);
	if (!(status & LDO1_STATUS_UP) || !io || !reset_and_wait_ready(RESET_SENSING)) {
		return false;
	}
	enum bus_result result = native_transfer(id_command, sizeof(id_command), id, sizeof(id));
	say("ftm5: sensing ID=%02x:%02x fw=%02x%02x result=%u\n", id[0], id[1], id[5], id[4], result);
	return result == BUS_OK && id[0] == 0x36 && id[1] == 0x39;
}

static bool
start_profile_sensing(vm_offset_t observer, uint32_t address)
{
	const uint8_t commands[][3] = { {0xa2, 2, 1}, {0xa0, 0, 0}, {0xa0, 0, 1} };
	const unsigned waits[] = {1, 10, 10};
	if (!(stock_probe_enabled() ? prepare_stock_probe() : prepare_donor_sensing(observer, address))) {
		return false;
	}
	if (fifo_sensing == 2) {
		if (!miui_sensing_commands()) {
			return false;
		}
	} else {
		for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
			if (!running()) {
				return false;
			}
			enum bus_result result = native_transfer(commands[i], sizeof(commands[i]), NULL, 0);
			say("ftm5: sensing command=%02x %02x %02x result=%u\n",
			    commands[i][0], commands[i][1], commands[i][2], result);
			if (result != BUS_OK || !cycle_wait(waits[i])) {
				return false;
			}
		}
	}
	sensing_echo = 0;
	sensing_on_count = 0;
	checking_sensing = true;
	bool ok = read_reports(true);
	checking_sensing = false;
	if (fifo_sensing == 2) {
		say("ftm5: sensing MIUI first FIFO ok=%u echo on_count=%u mask5=%u off=%u on_after_off=%u\n",
		    ok, sensing_on_count, (sensing_echo >> 3) & 1, (sensing_echo >> 1) & 1, (sensing_echo >> 4) & 1);
	} else {
		say("ftm5: sensing first FIFO ok=%u echo charger=%u off=%u on=%u\n",
		    ok, sensing_echo & 1, (sensing_echo >> 1) & 1, (sensing_echo >> 2) & 1);
	}
	if (ok && fifo_params == 1 && running()) {
		trace_touch_params();
	}
	return ok && running();
}

static bool
start_native(void)
{
	const uint8_t id_command[] = { 0xfa, 0x20, 0, 0, 0 };
	const uint8_t scan_on[] = { 0xa0, 0x00, 0x01 };
	uint8_t id[2] = {0};
	vm_offset_t observer = 0;
	uint32_t address = 0;

	if (!save_pin(&reset_pin, RESET_REG) || !save_pin(&enable_pin, VDDIO_ENABLE_REG) ||
	    !save_pin(&irq_pin, IRQ_REG) || !map_gpio(&bus_pins, SDA_REG, 0x1008)) {
		say("ftm5: native start could not take the board's GPIOs\n");
		goto failed;
	}
	sda_reg = bus_pins.reg;
	for (unsigned i = 0; i < 2; i++) {
		unsigned pin = i == 0 ? SDA : SCL;
		native_bus.found_cfg[i] = rd(GPIO_CFG(pin));
		native_bus.found_io[i] = rd(GPIO_IO(pin));
		if (native_bus.found_cfg[i] & ((0xfu << 2) | CFG_OUTPUT | (1u << 11))) {
			say("ftm5: SE17 pins are already configured for another owner\n");
			goto failed;
		}
	}

	if (!running()) {
		goto failed;
	}
	if (managed_supplies()) {
		observer = ldo1_observer();
		uint8_t status;
		if (!observer || !ldo1_status(observer, &status)) {
			goto failed;
		}
		address = avdd_enable_address();
		if (!address || !running()) {
			goto failed;
		}
		avdd_was_up = (status & LDO1_STATUS_UP) != 0;
		say("ftm5: cycle initial status=%02x vddio84=%u ldoc1 enable=%#x\n",
		    status, enable_pin.io & 1, address);
		__atomic_store_n(&pins_saved, true, __ATOMIC_RELEASE);
		if (fifo_probe == 2) {
			if (!start_linux_probe(observer, address)) {
				if (running()) {
					say("ftm5: Linux probe failed, restoring inherited state\n");
					release_contacts();
					restore_native(false);
				}
				return false;
			}
			if (fifo_trace_limit) {
				trace_ldo1_observer = observer;
			}
			return true;
		}
		if (!cycle_supplies(observer, address) || !reset_and_wait_ready(RESET_CYCLE)) {
			if (running()) {
				say("ftm5: cycle failed, restoring inherited state\n");
				restore_native(false);
			}
			return false;
		}
		if (fifo_trace_limit) {
			trace_ldo1_observer = observer;
		}
	} else {
		__atomic_store_n(&pins_saved, true, __ATOMIC_RELEASE);
		/* Use the firmware's AVDD state. Drive only the fixed I/O regulator and reset. */
		wr(reset_pin.map.reg + 4, 0);
		wr(reset_pin.map.reg, CFG_OUTPUT | CFG_PULL_UP | CFG_DRIVE_MA(8));
		wr(enable_pin.map.reg + 4, 2);
		wr(enable_pin.map.reg, enable_pin.config | CFG_OUTPUT);
		wr(irq_pin.map.reg, CFG_PULL_UP | CFG_DRIVE_MA(8));
		sleep_ms(10);                   /* fixed-regulator startup and the vendor's low reset pulse */
		wr(reset_pin.map.reg + 4, 2);
		sleep_ms(100);                  /* allow the controller firmware to finish starting */
	}

	enum bus_result result = native_transfer(id_command, sizeof(id_command), id, sizeof(id));
	if (!running()) {
		return false;
	}
	if (result != BUS_OK && fifo_cycle != 1) {
		say("ftm5: inherited supplies did not bring up I2C (%u)\n", result);
		wr(reset_pin.map.reg + 4, 0);
		if (enable_avdd()) {
			sleep_ms(10);
			wr(reset_pin.map.reg + 4, 2);
			sleep_ms(100);
			result = native_transfer(id_command, sizeof(id_command), id, sizeof(id));
		}
	}
	if (result != BUS_OK || id[0] != 0x36 || id[1] != 0x39) {
		say("ftm5: native chip ID %02x:%02x (I2C result %u), RESET %u VDDIO %u IRQ %u\n",
		    id[0], id[1], result, rd(reset_pin.map.reg + 4) & 1, rd(enable_pin.map.reg + 4) & 1, rd(irq_pin.map.reg + 4) & 1);
		restore_native(false);
		return false;
	}
	if (sensing_profile_enabled()) {
		if (!start_profile_sensing(observer, address)) {
			if (running()) {
				say("ftm5: sensing failed, restoring inherited state\n");
				release_contacts();
				restore_native(false);
			}
			return false;
		}
		return true;
	}
	if (native_transfer(scan_on, sizeof(scan_on), NULL, 0) != BUS_OK) {
		say("ftm5: active scan command did not complete\n");
		restore_native(false);
		return false;
	}
	return true;

failed:
	sda_reg = 0;
	unmap_gpio(&apps_rsc);
	unmap_gpio(&bus_pins);
	unmap_gpio(&irq_pin.map);
	unmap_gpio(&enable_pin.map);
	unmap_gpio(&reset_pin.map);
	return false;
}

/* Xiaomi fts_521/fts_lib/ftsCore.c fts_system_reset and pollForEvent.
 * One pulse on the already powered controller. Read single events before
 * enabling scan, without sending pre-READY data to the input queue.
 */
static bool
reset_and_wait_ready(enum reset_phase reset)
{
	const uint8_t command = FTM5_FIFO_READ;
	const char *phase = reset == RESET_CYCLE ? "cycle" : reset == RESET_SENSING ? "sensing" : "late";
	/* The donor's second reset has its first FIFO read 10ms after release,
	 * then up to 100 single reads at 10ms intervals. Keep the two existing
	 * Xiaomi polling paths unchanged.
	 */
	const unsigned attempts = reset == RESET_SENSING ? 100 : 50;
	const unsigned interval = reset == RESET_SENSING ? 10 : 2;
	uint8_t event[FTM5_REPORT_BYTES];
	unsigned busy = 0, nack = 0, errors = 0;

	if (!running()) {
		return false;
	}
	wr(reset_pin.map.reg + 4, 0);
	sleep_ms(10);
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return false;
	}
	wr(reset_pin.map.reg + 4, 2);
	if (reset == RESET_CYCLE && !cycle_wait(50)) {
		return false;
	}
	for (unsigned attempt = 1; attempt <= attempts; attempt++) {
		sleep_ms(interval);
		if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
			return false;
		}
		enum bus_result result = native_transfer(&command, 1, event, sizeof(event));
		if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
			return false;
		}
		if (result == BUS_BUSY || result == BUS_NACK) {
			busy += result == BUS_BUSY;
			nack += result == BUS_NACK;
			continue;
		}
		if (result != BUS_OK) {
			return report_read_failed(result);
		}
		if (ftm5_cepheus_gesture_record(&slots, event)) {
			continue;
		}
		if (event[0] == 0xf3) {
			errors++;
			say("ftm5: %s reset error %u: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    phase, errors, event[0], event[1], event[2], event[3], event[4], event[5], event[6], event[7]);
			/* Xiaomi ftsError.c stops pollForEvent on watchdog or ESD.
			 * Do not power-cycle or issue another reset in this diagnostic.
			 */
			if (event[1] == 0x06 || event[1] == 0xf0) {
				say("ftm5: fatal reset error, stopping native touch\n");
				restore_native(false);
				return false;
			}
		} else if (event[0] == 0x03) {
			if (reset != RESET_LATE) {
				say("ftm5: %s reset READY attempt=%u busy=%u nack=%u errors=%u remaining=%u ms=%u\n",
				    phase, attempt, busy, nack, errors, event[7] & 0x1f, (unsigned)(now_us() / 1000));
			} else {
				say("ftm5: late reset READY attempt=%u busy=%u nack=%u errors=%u remaining=%u\n",
				    attempt, busy, nack, errors, event[7] & 0x1f);
			}
			if (reset != RESET_SENSING) {
				sleep_ms(2); /* pollForEvent waits one tick even after matching READY. */
			}
			return running();
		}
	}
	say("ftm5: %s reset READY timeout busy=%u nack=%u errors=%u, stopping native touch\n",
	    phase, busy, nack, errors);
	restore_native(false);
	return false;
}

/* ftsCore.c readSysInfo: ssTchTxStrenAddr and ssTchRxStrenAddr.
 * The two SS_STRENGTH vectors must be disjoint, beyond the 208-byte
 * SysInfo block and entirely within the A6 address space.
 */
static bool
self_frame_addresses(const uint8_t info[158])
{
	unsigned tx = sysinfo_le16(info + 148), rx = sysinfo_le16(info + 156);
	unsigned tx_end = tx + 2 * MATRIX_TX, rx_end = rx + 2 * MATRIX_RX;
	if (info[0] != 0xa5 || info[1] != 1 || info[84] != MATRIX_TX || info[85] != MATRIX_RX ||
	    tx < 208 || rx < 208 || tx_end > 0x10000 || rx_end > 0x10000 || (tx < rx_end && rx < tx_end)) {
		say("ftm5: SS refused header=%02x:%02x shape=%ux%u tx=%04x rx=%04x\n",
		    info[0], info[1], info[84], info[85], tx, rx);
		return false;
	}
	self_frame.tx_base = tx;
	self_frame.rx_base = rx;
	say("ftm5: SS_STRENGTH tx=%04x rx=%04x interval=2s limit=300\n", tx, rx);
	return true;
}

static bool
self_frame_read(unsigned address, uint8_t *data, unsigned size)
{
	const uint8_t command[] = {0xa6, (uint8_t)(address >> 8), (uint8_t)address};
	if (!running() || slots.gesture_data_pending || !(rd(irq_pin.map.reg + 4) & 1)) {
		return false;
	}
	enum bus_result result = native_transfer(command, sizeof(command), data, size);
	if (!running()) {
		return false;
	}
	if (result != BUS_OK) {
		self_frame.next = 0;
		say("ftm5: SS disabled after read error address=%04x result=%u\n", address, result);
		return false;
	}
	return true;
}

static void
trace_self_frame(void)
{
	if (!self_frame.next || mach_absolute_time() < self_frame.next) {
		return;
	}
	if (!self_frame.tx_base) {
		/* Read the reset-loaded SysInfo once, in a separate worker tick.
		 * No A4 request or change of scan mode.
		 */
		uint8_t info[158];
		if (self_frame_read(0, info, sizeof(info)) && !self_frame_addresses(info)) {
			self_frame.next = 0;
		}
		return;
	}
	/* Two asynchronous vectors, not a latched frame. If IRQ intervenes
	 * between reads discard TX and retry a complete pair on a later tick.
	 */
	uint8_t tx[2 * MATRIX_TX], rx[2 * MATRIX_RX];
	if (!self_frame_read(self_frame.tx_base, tx, sizeof(tx))) {
		return;
	}
	unsigned tx_ms = (unsigned)(now_us() / 1000);
	if (!self_frame_read(self_frame.rx_base, rx, sizeof(rx))) {
		return;
	}
	unsigned rx_ms = (unsigned)(now_us() / 1000);
	/* 50 signed 16-bit values including separators fit in log.h's 400 bytes. */
	char values[7 * (MATRIX_TX + MATRIX_RX) + 4];
	unsigned used = 0;
	for (unsigned i = 0; i < MATRIX_TX + MATRIX_RX; i++) {
		const uint8_t *p = i < MATRIX_TX ? tx + 2 * i : rx + 2 * (i - MATRIX_TX);
		int n = snprintf(values + used, sizeof(values) - used, "%s%d",
		    i == 0 ? "" : i == MATRIX_TX ? " rx=" : ",", (int16_t)sysinfo_le16(p));
		if (n < 0 || (unsigned)n >= sizeof(values) - used) {
			self_frame.next = 0;
			return;
		}
		used += (unsigned)n;
	}
	say("ftm5: SS n=%u ms=%u/%u tx=%s\n", ++self_frame.scans, tx_ms, rx_ms, values);
	if (self_frame.scans == 300) {
		self_frame.next = 0;
	} else {
		clock_interval_to_deadline(2, NSEC_PER_SEC, &self_frame.next);
	}
}

static unsigned
trace_matrix_base(const uint8_t info[142])
{
	/* ftsCore.c readSysInfo: msTchStrenAddr follows raw and filter.
	 * Require this panel's shape and a complete frame beyond SysInfo.
	 */
	unsigned base = sysinfo_le16(info + 140);
	if (info[84] != MATRIX_TX || info[85] != MATRIX_RX ||
	    base < 208 || base + MATRIX_TX * MATRIX_ROW_BYTES > 0x10000) {
		say("ftm5: matrix refused tx=%u rx=%u base=%04x\n", info[84], info[85], base);
		return 0;
	}
	return base;
}

static void
trace_matrix_row(void)
{
	/* Xiaomi fts.c fts_strength_frame_show reads MS_STRENGTH during active
	 * scan. ftsFrame.c getFrameData uses a big-endian A6 address and signed
	 * little-endian samples. Read one row at a time to keep FIFO latency low.
	 */
	if (!matrix.next || slots.gesture_data_pending || mach_absolute_time() < matrix.next ||
	    __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || !(rd(irq_pin.map.reg + 4) & 1)) {
		return;
	}
	unsigned tx = matrix.row;
	unsigned address = matrix.base + tx * MATRIX_ROW_BYTES;
	const uint8_t command[] = {0xa6, (uint8_t)(address >> 8), (uint8_t)address};
	uint8_t row[MATRIX_ROW_BYTES];
	clock_interval_to_deadline(60, NSEC_PER_MSEC, &matrix.next);
	enum bus_result result = native_transfer(command, sizeof(command), row, sizeof(row));
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (result != BUS_OK) {
		matrix.next = 0;
		say("ftm5: matrix disabled after read error tx=%u result=%u\n", tx, result);
		return;
	}
	for (unsigned rx = 0; rx < MATRIX_RX; rx++) {
		int value = (int16_t)sysinfo_le16(row + 2 * rx);
		if (matrix.scans == 0) {
			matrix.baseline[tx][rx] = (int16_t)value;
		}
		int diff = value - matrix.baseline[tx][rx];
		unsigned delta = (unsigned)(diff < 0 ? -diff : diff);
		bool first = tx == 0 && rx == 0;
		if (first || value < matrix.minimum) {
			matrix.minimum = value;
		}
		if (first || value > matrix.maximum) {
			matrix.maximum = value;
		}
		if (first || delta > matrix.peak_delta) {
			matrix.peak_delta = delta;
			matrix.peak_tx = tx;
			matrix.peak_rx = rx;
			matrix.peak_value = value;
		}
		if ((tx == 7 || tx == 8) && (rx == 16 || rx == 17)) {
			matrix.center[2 * (tx - 7) + rx - 16] = (int16_t)value;
		}
	}
	if (++matrix.row == MATRIX_TX) {
		matrix.row = 0;
		matrix.scans++;
		say("ftm5: matrix scan=%u min=%d max=%d delta=%u tx=%u rx=%u value=%d baseline=%d center=%d/%d/%d/%d\n",
		    matrix.scans, matrix.minimum, matrix.maximum, matrix.peak_delta, matrix.peak_tx, matrix.peak_rx,
		    matrix.peak_value, matrix.baseline[matrix.peak_tx][matrix.peak_rx],
		    matrix.center[0], matrix.center[1], matrix.center[2], matrix.center[3]);
		if (matrix.scans == 300) {
			matrix.next = 0;
		}
	}
}

static void
trace_reset_info(void)
{
	/* ftsCore.c readSysInfo(0): reset loads the 208-byte block, read only
	 * through scrRxLen or msTchStrenAddr. Skip 16-byte die and release fields, two 32-bit
	 * CRCs and 8 reserved bytes between protocol and screen resolution.
	 */
	const uint8_t info_command[] = {0xa6, 0, 0};
	const uint8_t crc_command[] = {0xfa, 0x20, 0, 0, 0x78};
	uint8_t info[142], crc;
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	enum bus_result result = native_transfer(info_command, sizeof(info_command), info, fifo_matrix ? sizeof(info) : 86);
	if (result != BUS_OK) {
		say("ftm5: late SysInfo read failed result=%u\n", result);
	} else if (info[0] != 0xa5 || info[1] != 0x01) {
		say("ftm5: late SysInfo invalid header=%02x:%02x\n", info[0], info[1]);
	} else {
		say("ftm5: late SysInfo fw=%04x cfg=%04x cx=%04x AFE(cfg/cx/panel)=%02x/%02x/%02x protocol=%02x screen=%ux%u tx=%u rx=%u\n",
		    sysinfo_le16(info + 16), sysinfo_le16(info + 20), sysinfo_le16(info + 24),
		    info[28], info[29], info[30], info[31], sysinfo_le16(info + 80), sysinfo_le16(info + 82), info[84], info[85]);
		if (fifo_matrix) {
			matrix.base = trace_matrix_base(info);
		}
	}
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	/* fts_crc_check, ADDR_CRC and CRC_MASK. Config/CX have separate FIFO errors. */
	result = native_transfer(crc_command, sizeof(crc_command), &crc, 1);
	if (result == BUS_OK) {
		say("ftm5: late CRC register=%02x code_status=%u\n", crc, crc & 3);
	} else {
		say("ftm5: late CRC read failed result=%u\n", result);
	}
}

static void
trace_rearm(void)
{
	/* Diagnostic, one attempt after UI startup. The OFF/50ms/ON sequence is
	 * Xiaomi fts_init_sensing, fts.c and ftsTest.h WAIT_AFTER_SENSEOFF.
	 * It never changes IER, firmware or persistent controller storage.
	 */
	const uint8_t id_command[] = {0xfa, 0x20, 0, 0, 0};
	const uint8_t ier_command[] = {0xfa, 0x20, 0, 0, 0x29};
	const uint8_t off[] = {0xa0, 0, 0}, on[] = {0xa0, 0, 1};
	uint8_t id[2] = {0}, ier = 0;
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	enum bus_result result = native_transfer(id_command, sizeof(id_command), id, sizeof(id));
	if (result != BUS_OK || id[0] != 0x36 || id[1] != 0x39) {
		say("ftm5: late rearm refused ID=%02x:%02x result=%u\n", id[0], id[1], result);
		return;
	}
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	result = native_transfer(ier_command, sizeof(ier_command), &ier, 1);
	say("ftm5: late check ID=36:39 IER=%#x result=%u reset=%#x enable=%#x irq=%#x\n",
	    ier, result, rd(reset_pin.map.reg + 4), rd(enable_pin.map.reg + 4), rd(irq_pin.map.reg + 4));
	if (result != BUS_OK || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
	    !(rd(reset_pin.map.reg + 4) & 1) || !(rd(enable_pin.map.reg + 4) & 1)) {
		return;
	}
	if (fifo_rearm == 2) {
		if (!reset_and_wait_ready(RESET_LATE)) {
			return;
		}
		trace_reset_info();
	} else {
		result = native_transfer(off, sizeof(off), NULL, 0);
		say("ftm5: late Sense OFF result=%u\n", result);
		if (result != BUS_OK) {
			return;
		}
		sleep_ms(50);
	}
	if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	result = native_transfer(on, sizeof(on), NULL, 0);
	say("ftm5: late Sense ON result=%u\n", result);
	if (result == BUS_OK && matrix.base && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
		clock_interval_to_deadline(5, NSEC_PER_SEC, &matrix.next);
		say("ftm5: matrix MS_STRENGTH base=%04x delay=5s row=60ms limit=300, scan 1 is baseline\n",
		    matrix.base);
	}
}

/* fts_proc.c CMD_DIAGNOSTIC reads the live scan buffers directly. A6
 * takes a big-endian address with no I2C dummy. Preserve wire order for
 * the host (getFrameData treats all kinds as signed little-endian).
 * No guarantee of same-frame data, even between TX and RX of one kind.
 */
static void
trace_raw_frame(bool busy)
{
	static const char digits[] = "0123456789abcdef";
	uint64_t now = now_us(), first = raw_frame.worker + (fifo_raw_early ? RAW_PERIOD_US : RAW_START_US);
	if (now < first + raw_frame.next * RAW_PERIOD_US || !running()) { return; }
	uint64_t index = (now - first) / RAW_PERIOD_US;
	if (index >= RAW_SLOTS) {
		raw_frame.live = false;
		say("ftm5: stage=ss_stop reason=deadline samples=%u skipped=%u\n",
		    raw_frame.samples, RAW_SLOTS - raw_frame.samples);
		return;
	}
	/* Consume a nominal slot even if an IRQ, a continuation or a failed
	 * FIFO read takes priority. Never replay a missed slot. A finger may
	 * be held down for the duration of a successful sample.
	 */
	unsigned slot = (unsigned)index, count = raw_role_count(), role = slot % count;
	const struct raw_field *field = raw_field_at(role);
	raw_frame.next = slot + 1;
	if (busy || slots.gesture_data_pending || !(rd(irq_pin.map.reg + 4) & 1)) { return; }
	unsigned base = raw_frame.base[role], size = field->size;
	const uint8_t command[] = {0xa6, (uint8_t)(base >> 8), (uint8_t)base};
	uint8_t bytes[MATRIX_ROW_BYTES];
	char hex[2 * MATRIX_ROW_BYTES + 1] = "-";
	uint64_t begin = now_us();
	if (!running() || begin >= first + raw_frame.next * RAW_PERIOD_US) { return; }
	/* ABBA by nominal four-vector cycle. A skipped slot cannot shift the
	 * selection. Mode 2 already uses B for all native transfers.
	 */
	if (fifo_scl == 1) {
		unsigned phase = (slot / RAW_ROLES) % 4;
		scl_wait_high = phase == 1 || phase == 2;
	}
	bool guarded = scl_wait_high;
	/* Exclude this read from any still-pending startup/IRQ timing trace. */
	raw_frame.reading = true;
	enum bus_result result = native_transfer(command, sizeof(command), bytes, size);
	raw_frame.reading = false;
	if (fifo_scl == 1) { scl_wait_high = false; }
	uint64_t end = now_us();
	if (!running()) { return; }
	if (result == BUS_OK) {
		for (unsigned i = 0; i < size; i++) {
			hex[2 * i] = digits[bytes[i] >> 4];
			hex[2 * i + 1] = digits[bytes[i] & 15];
		}
		hex[2 * size] = 0;
		raw_frame.samples++;
	} else {
		raw_frame.live = false;
	}
	say("ftm5: stage=ss slot=%u cycle=%u role=%s begin_us=%llu end_us=%llu rc=%d rawhex=%s%s\n",
	    slot, slot / count, field->name, (unsigned long long)begin, (unsigned long long)end,
	    result == BUS_OK ? 0 : -5, hex, linux_bit_phases ? " bus=C" :
	    (fifo_scl ? (guarded ? " bus=B" : " bus=A") : ""));
}

static void
native_thread(__unused void *argument, __unused wait_result_t wait_result)
{
	scl_wait_high = fifo_scl >= 2;
	linux_bit_phases = fifo_scl == 3;
	timing.live = fifo_probe == 2 && fifo_timing == 1;
	pin_trace.live = fifo_probe == 2 && fifo_pins == 1;
	pmic_trace.live = fifo_probe == 2 && fifo_pmic == 1;
	if (pin_trace.live && fifo_panel) { map_panel_trace(); }
	if (start_native()) {
		unsigned failures = 0;
		unsigned polls = 0, irq_low = 0, reads = 0, read_failures = 0, forced = 0;
		uint64_t trace_health_at = 0, next_poll = 0, rearm_at = 0;
		if (fifo_rearm) {
			clock_interval_to_deadline(90, NSEC_PER_SEC, &rearm_at);
		} else if (fifo_matrix == 2) {
			clock_interval_to_deadline(90, NSEC_PER_SEC, &self_frame.next);
		}
		if (fifo_trace_limit || timing.live || pin_trace.live || pmic_trace.live || r2_sysinfo_pending) {
			clock_interval_to_deadline(10, NSEC_PER_SEC, &trace_health_at);
		}
		if (fifo_trace_limit && fifo_probe != 2) {
			const uint8_t ier_command[] = {0xfa, 0x20, 0, 0, 0x29};
			uint8_t ier = 0;
			enum bus_result result = native_transfer(ier_command, sizeof(ier_command), &ier, 1);
			say("ftm5: trace IER result=%u value=%#x reset=%#x enable=%#x irq=%#x\n",
			    result, ier, rd(reset_pin.map.reg + 4), rd(enable_pin.map.reg + 4), rd(irq_pin.map.reg + 4));
		}
		if (fifo_poll_ms) {
			clock_interval_to_deadline(fifo_poll_ms, NSEC_PER_MSEC, &next_poll);
		}
		if (fifo_probe == 2) {
			if (fifo_trace_limit == 512) {
				__atomic_store_n(&hakios_bench_fifo_after, fifo_trace_after, __ATOMIC_RELEASE);
				say("ftm5: extended ui limit=%u after_ticks=%llu\n",
				    fifo_trace_limit, (unsigned long long)fifo_trace_after);
			}
			say("ftm5: Linux probe ready, SYS F1 verified, active scan; waiting for GPIO122 ms=%u\n",
			    (unsigned)(now_us() / 1000));
		} else if (fifo_cycle == 1) {
			say("ftm5: native touch ready, chip 36:39, active scan; waiting for GPIO122 ms=%u\n",
			    (unsigned)(now_us() / 1000));
		} else {
			say("ftm5: native touch ready, chip 36:39, active scan; waiting for GPIO122\n");
		}
		if (timing.live) { timing.worker = now_us(); }
		if (raw_frame.live) {
			raw_frame.worker = timing.live ? timing.worker : now_us();
			if (fifo_raw_early) {
				say("ftm5: stage=ss_window start_us=%u end_us=%u\n",
				    RAW_PERIOD_US, (RAW_SLOTS + 1) * RAW_PERIOD_US);
			}
			if (fifo_raw == 2) {
				say("ftm5: stage=ss_map worker_us=%llu txraw=%04x rxraw=%04x txbase=%04x rxbase=%04x txstr=%04x rxstr=%04x\n",
				    (unsigned long long)raw_frame.worker, raw_frame.base[0], raw_frame.base[1],
				    raw_frame.base[2], raw_frame.base[3], raw_frame.base[4], raw_frame.base[5]);
			} else {
				say("ftm5: stage=ss_map worker_us=%llu txraw=%04x rxraw=%04x txstr=%04x rxstr=%04x\n",
				    (unsigned long long)raw_frame.worker, raw_frame.base[0], raw_frame.base[1],
				    raw_frame.base[2], raw_frame.base[3]);
			}
		}
		while (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
			if (rearm_at && mach_absolute_time() >= rearm_at && !slots.active && !slots.gesture_data_pending) {
				rearm_at = 0;
				trace_rearm();
				if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
					break;
				}
			}
			polls++;
			bool irq = !(rd(irq_pin.map.reg + 4) & 1);
			bool poll = !irq && fifo_poll_ms && !slots.gesture_data_pending && mach_absolute_time() >= next_poll;
			if (irq || poll) {
				if (timing.live) {
					/* A sampled low, not the timestamp of a hardware edge.
					 * A remainder read shares its first record's sample.
					 */
					timing.sample = now_us();
					timing.source = irq ? TIME_IRQ : TIME_POLL;
				}
				if (pin_trace.live && irq && !irq_low && !sample_pins(PIN_IRQ)) { break; }
				irq_low += irq;
				forced += poll;
				reads++;
				if (fifo_poll_ms) {
					clock_interval_to_deadline(fifo_poll_ms, NSEC_PER_MSEC, &next_poll);
				}
				if (read_reports(poll)) {
					failures = 0;
				} else if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
					break;
				} else {
					read_failures++;
					if (++failures == 16) {
						say("ftm5: too many FIFO read failures; stopping\n");
						release_contacts();
						restore_native(false);
						break;
					}
				}
			}
			if (matrix.next && !failures) {
				trace_matrix_row();
			} else if (self_frame.next && !failures) {
				trace_self_frame();
			} else if (raw_frame.live) {
				trace_raw_frame(irq || poll || failures);
			}
			if ((pin_trace.live || pmic_trace.live) && mach_absolute_time() >= trace_health_at) {
				if (pin_trace.live && !sample_pins(PIN_LATE)) { break; }
				if (pmic_trace.live && !sample_ldo1(PMIC_LATE)) { break; }
				if (pin_trace.live) { dump_pins(); }
				if (pmic_trace.live) { dump_ldo1(); }
			}
			if (timing.live && !slots.active && !slots.gesture_data_pending && mach_absolute_time() >= trace_health_at) {
				dump_timing();
			}
			if (r2_sysinfo_pending && !irq && !slots.active && !slots.gesture_data_pending &&
			    mach_absolute_time() >= trace_health_at) {
				dump_r2_sysinfo();
			}
			if (fifo_trace_limit && mach_absolute_time() >= trace_health_at) {
				say("ftm5: trace polls=%u irq_low=%u reads=%u forced=%u nonempty=%u failed=%u active=%#x pending=%u\n",
				    polls, irq_low, reads, forced, fifo_nonempty, read_failures, slots.active, (unsigned)slots.gesture_data_pending);
				trace_supply_state();
				clock_interval_to_deadline(10, NSEC_PER_SEC, &trace_health_at);
			}
			sleep_ms(8);
		}
	}
	if (fifo_trace_limit == 512)
		__atomic_store_n(&hakios_bench_fifo_after, 0, __ATOMIC_RELEASE);
	if (pin_trace.live) { dump_pins(); }
	if (pmic_trace.live) { dump_ldo1(); }
	if (timing.live) { dump_timing(); }
	if (r2_sysinfo_pending) { dump_r2_sysinfo(); }
	thread_terminate(current_thread());
}

void
hakios_ftm5_cepheus_init(void)
{
	thread_t thread;
	uint32_t ramlog = 0;
	PE_parse_boot_argn("ftm5_trace", &fifo_trace_limit, sizeof(fifo_trace_limit));
	PE_parse_boot_argn("ftm5_poll", &fifo_poll_ms, sizeof(fifo_poll_ms));
	PE_parse_boot_argn("ftm5_rearm", &fifo_rearm, sizeof(fifo_rearm));
	PE_parse_boot_argn("ftm5_matrix", &fifo_matrix, sizeof(fifo_matrix));
	PE_parse_boot_argn("ftm5_cycle", &fifo_cycle, sizeof(fifo_cycle));
	PE_parse_boot_argn("ftm5_probe", &fifo_probe, sizeof(fifo_probe));
	PE_parse_boot_argn("ftm5_pins", &fifo_pins, sizeof(fifo_pins));
	PE_parse_boot_argn("ftm5_panel", &fifo_panel, sizeof(fifo_panel));
	if (fifo_panel && (fifo_panel != 1 || fifo_probe != 2 || fifo_pins != 1)) {
		say("ftm5: ftm5_panel=1 requires ftm5_probe=2 ftm5_pins=1, not starting\n");
		return;
	}
	PE_parse_boot_argn("ftm5_pmic", &fifo_pmic, sizeof(fifo_pmic));
	PE_parse_boot_argn("ftm5_boost", &fifo_boost, sizeof(fifo_boost));
	if (fifo_boost) {
		uint32_t haptic = 1;
		PE_parse_boot_argn("haptic", &haptic, sizeof(haptic));
		if (fifo_boost != 1 || fifo_probe != 2 || fifo_panel != 1 || fifo_pmic != 1 || haptic != 0) {
			say("ftm5: ftm5_boost=1 requires ftm5_probe=2 ftm5_panel=1 ftm5_pmic=1 haptic=0, not starting\n");
			return;
		}
	}
	if (fifo_pmic && (fifo_probe != 2 || fifo_pmic != 1)) {
		say("ftm5: ftm5_pmic=1 requires ftm5_probe=2, not starting\n");
		return;
	}
	PE_parse_boot_argn("ftm5_pre_power", &fifo_pre_power, sizeof(fifo_pre_power));
	if (fifo_pre_power && (fifo_probe != 2 || fifo_pre_power != 1)) {
		say("ftm5: ftm5_pre_power=1 requires ftm5_probe=2, not starting\n");
		return;
	}
	PE_parse_boot_argn("ftm5_ramlog", &ramlog, sizeof(ramlog));
	PE_parse_boot_argn("ftm5_raw", &fifo_raw, sizeof(fifo_raw));
	PE_parse_boot_argn("ftm5_raw_early", &fifo_raw_early, sizeof(fifo_raw_early));
	if (fifo_raw_early && (fifo_raw_early != 1 || fifo_raw != 2 || fifo_probe != 2 || ramlog != 1)) {
		say("ftm5: ftm5_raw_early=1 requires ftm5_raw=2 ftm5_probe=2 ftm5_ramlog=1, not starting\n");
		return;
	}
	PE_parse_boot_argn("ftm5_scl", &fifo_scl, sizeof(fifo_scl));
	PE_parse_boot_argn("ftm5_sysinfo", &fifo_sysinfo, sizeof(fifo_sysinfo));
	if (fifo_sysinfo && (fifo_sysinfo != 1 || fifo_probe != 2 || ramlog != 1)) {
		say("ftm5: ftm5_sysinfo=1 requires ftm5_probe=2 ftm5_ramlog=1, not starting\n");
		return;
	}
	if (fifo_scl && (fifo_probe != 2 || ramlog != 1 || fifo_scl > 3 || (fifo_scl == 1 && fifo_raw != 1))) {
		say("ftm5: ftm5_scl=1..3 requires ftm5_probe=2 ftm5_ramlog=1 and mode 1 requires ftm5_raw=1, not starting\n");
		return;
	}
	if (fifo_raw && (fifo_probe != 2 || ramlog != 1 || fifo_raw > 2)) {
		say("ftm5: ftm5_raw=1/2 requires ftm5_probe=2 ftm5_ramlog=1, not starting\n");
		return;
	}
	if (ramlog && (fifo_probe != 2 || ramlog != 1)) {
		say("ftm5: ftm5_ramlog=1 requires ftm5_probe=2, not starting\n");
		return;
	}
	if (fifo_pins && (fifo_probe != 2 || fifo_pins != 1)) {
		say("ftm5: ftm5_pins=1 requires ftm5_probe=2, not starting\n");
		return;
	}
	if (fifo_probe == 2) {
		PE_parse_boot_argn("ftm5_timing", &fifo_timing, sizeof(fifo_timing));
		PE_parse_boot_argn("ftm5_defer_ready", &fifo_defer_ready, sizeof(fifo_defer_ready));
	}
	if (managed_supplies()) {
		PE_parse_boot_argn("ftm5_off_ms", &fifo_off_ms, sizeof(fifo_off_ms));
		PE_parse_boot_argn("ftm5_power_order", &fifo_power_order, sizeof(fifo_power_order));
	}
	PE_parse_boot_argn("ftm5_sensing", &fifo_sensing, sizeof(fifo_sensing));
	if (sensing_profile_enabled() || fifo_probe == 2) {
		PE_parse_boot_argn("ftm5_params", &fifo_params, sizeof(fifo_params));
	}
	if (linux_probe_conflict()) {
		say("ftm5: ftm5_probe=2 accepts ftm5_trace, ftm5_timing=1, ftm5_pins=1, ftm5_panel=1, ftm5_pmic=1, ftm5_pre_power=1, ftm5_ramlog=1, ftm5_raw=1/2 (with ramlog), ftm5_scl=1..3, ftm5_defer_ready=1 and ftm5_poll=80; conflicting touch options, not starting\n");
		return;
	}
	fifo_ramlog = ramlog == 1;
	if (fifo_rearm != 1 && fifo_rearm != 2) {
		fifo_rearm = 0;
	}
	if (!(fifo_rearm == 2 && fifo_matrix == 1) &&
	    !(fifo_matrix == 2 && sensing_profile_enabled() && !fifo_rearm)) {
		fifo_matrix = 0;
	}
	if (fifo_poll_ms && (fifo_poll_ms < 40 || fifo_poll_ms > 200)) {
		fifo_poll_ms = 0;
	}
	fifo_trace_limit = ftm5_ui_trace_limit(fifo_trace_limit);
	if (fifo_trace_limit) {
		clock_interval_to_deadline(90, NSEC_PER_SEC, &fifo_trace_after);
	}

	if (kernel_thread_start(native_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		say("ftm5: cannot start the native touch thread\n");
	}
}
