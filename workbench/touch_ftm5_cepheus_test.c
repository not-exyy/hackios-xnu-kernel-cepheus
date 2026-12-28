/* Exercise the cepheus identity probe and FIFO against the shared open-drain I2C model. */
#include "fakekernel.h"
#include <assert.h>
#include "board/board.h"

#define I2C_DEVICE_SDA 55
#define I2C_DEVICE_SCL 56
#define I2C_DEVICE_ADDRESS 0x49
#include "i2c_device_model.h"

#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define VM_WIMG_IO 2
static void touch_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline);
#define clock_interval_to_deadline touch_deadline
static void touch_delay(uint32_t interval, uint32_t scale);
static void touch_time_ns(uint64_t ticks, uint64_t *ns);
/* For a single SCL pulse, separate the controller's release from the
 * physical rising edge and the master's first observation of high.
 * The host clock runs in nanoseconds. GPIO writes take no simulated time.
 */
static struct {
	bool live;
	uint64_t ns, stretch, release, first_high, sample, fall;
} wave;
static uint64_t touch_ticks(void) { return wave.live ? (wave.ns += 10) : mach_absolute_time(); }
#define mach_absolute_time touch_ticks
#define delay_for_interval touch_delay
#define absolutetime_to_nanoseconds touch_time_ns
extern void loader_log_line(const char *line);
#define loader_log_line touch_log_line
/* Keep the real board/log.h formatter. Spy on only its final console call.
 * The RAM cases invoke init once with a rejected thread start and then run
 * the same native worker under this model's joinable thread harness.
 */
static struct {
	bool irq, reject;
	unsigned sent, saved;
	uint64_t us;
	char latest[400];
} console;
static int __printflike(1, 2) touch_console(const char *format, ...);
#define printf(...) touch_console(__VA_ARGS__)
#define ml_get_interrupts_enabled() console.irq
#define kernel_thread_start(fn, arg, out) (console.reject ? KERN_FAILURE : (kernel_thread_start)(fn, arg, out))
#include "board/ftm5_cepheus.c"
#undef kernel_thread_start
#undef ml_get_interrupts_enabled
#undef printf
#undef loader_log_line
#undef clock_interval_to_deadline
#undef delay_for_interval
#undef absolutetime_to_nanoseconds
#undef mach_absolute_time

/* The standalone touch model supplies the timestamp normally shared with the GPU. */
uint64_t hakios_bench_fifo_after;

static struct hakios_board phone = { .name = "cepheus", .soc = "sm8150", .features = HAKIOS_HAS_TOUCH_FTM5_CEPHEUS };
const struct hakios_board *hakios_board(void) { return &phone; }
bool hakios_board_has(uint32_t feature) { return (phone.features & feature) != 0; }

static struct hakios_touch posted[FTM5_FIFO_LIMIT];
static unsigned post_count;
static const uint8_t (*fifo)[FTM5_REPORT_BYTES];
static unsigned fifo_size, fifo_at;
static bool nack_after_first, clock_fail_in_response;

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	assert(fifo && post_count < FTM5_FIFO_LIMIT);
	posted[post_count++] = (struct hakios_touch){ 0, type, finger, x, y };
}

static uint8_t
fifo_byte(uint8_t reg)
{
	assert(reg == FTM5_FIFO_READ && fifo_at < fifo_size);
	unsigned at = fifo_at++;
	if (clock_fail_in_response && at == 0) {
		device.scl_low = true;
		device.stretch_left = 1000000;
	}
	if (at == 7) {
		if (nack_after_first) {
			device.absent = true;
		}
		return (uint8_t)(fifo_size / FTM5_REPORT_BYTES - 1);
	}
	return fifo[at / FTM5_REPORT_BYTES][at % FTM5_REPORT_BYTES];
}

static void drain(const uint8_t events[][FTM5_REPORT_BYTES], unsigned count);

static void
test_read_errors(const char *which)
{
	sda_reg = SDA_REG;
	device.read = fifo_byte;
	device.streams = true;
	device.stream_register = FTM5_FIFO_READ;
	if (!strcmp(which, "poll_empty")) {
		const uint8_t events[][8] = {{0}, {0x13, 0x01}};
		fifo = events; fifo_size = sizeof(events); fifo_at = 0;
		assert(read_reports(true) && fifo_at == 8 && post_count == 0);
		assert(read_reports(false) && fifo_at == 16 && post_count == 1);
		assert(posted[0].type == HAKIOS_TOUCH_DOWN && slots.active == 1);
		fifo = NULL;
		return;
	}
	const uint8_t header[][8] = {{0x53, 0x02, 0x18}, {0x13, 0x41}};
	const uint8_t pending[][8] = {{0x13, 0x41}, {0x33, 0x01}};
	bool was_pending = !strcmp(which, "gesture_nack_pending");
	slots.active = was_pending ? 1 : 0x0f;
	slots.gesture_data_pending = was_pending;
	fifo = was_pending ? pending : header;
	fifo_size = 16;
	fifo_at = 0;
	if (!strcmp(which, "fifo_partial")) {
		clock_fail_in_response = true;
		assert(!read_reports(false));
		assert(stopping && !slots.active && !slots.gesture_data_pending);
		assert(post_count == 4);
		for (unsigned i = 0; i < post_count; ++i) {
			assert(posted[i].type == HAKIOS_TOUCH_UP);
		}
	} else {
		nack_after_first = true;
		assert(!read_reports(false) && fifo_at == 8 && !post_count && !stopping);
		assert(slots.gesture_data_pending == !was_pending);
		nack_after_first = device.absent = false;
		assert(read_reports(false) && fifo_at == 16 && !slots.gesture_data_pending);
		if (was_pending) {
			assert(post_count == 1 && posted[0].type == HAKIOS_TOUCH_UP && !slots.active);
		} else {
			assert(!post_count && slots.active == 0x0f);
			const uint8_t real_fifth[][8] = {{0x13, 0x41}};
			drain(real_fifth, 1);
			assert(post_count == 1 && posted[0].type == HAKIOS_TOUCH_DOWN && slots.active == 0x1f);
		}
	}
	fifo = NULL;
}

static void
drain(const uint8_t events[][FTM5_REPORT_BYTES], unsigned count)
{
	assert(count && count <= FTM5_FIFO_LIMIT);
	fifo = events;
	fifo_size = count * FTM5_REPORT_BYTES;
	fifo_at = 0;
	assert(read_reports(false));
	assert(fifo_at == fifo_size && !device.driven_high && !model.elsewhere);
	fifo = NULL;
}

static void
test_reports(const char *which)
{
	sda_reg = SDA_REG;
	device.read = fifo_byte;
	device.streams = true;
	device.stream_register = FTM5_FIFO_READ;
	if (!strcmp(which, "reports")) {
		const uint8_t events[][8] = {
			{0x13, 0x91}, {0x23, 0x91, 0x37, 0x34, 0x92}, {0x33, 0x91},
			{0x33, 0x91}, {0x13, 0xa1}, {0x13, 0x10}, {0}, {0x13, 0x01}
		};
		drain(events, 8);
		assert(post_count == 3 && !slots.active);
		assert(posted[0].type == HAKIOS_TOUCH_DOWN && !posted[0].x && !posted[0].y);
		assert(posted[1].type == HAKIOS_TOUCH_MOVE && posted[2].type == HAKIOS_TOUCH_UP);
		for (unsigned i = 0; i < post_count; ++i) {
			assert(posted[i].finger == 9);
			if (i) { assert(posted[i].x == 65535 && posted[i].y == 65535); }
		}
	} else if (!strcmp(which, "gesture")) {
		const uint8_t events[][8] = {
			{0x13, 0x01}, {0x53, 0x02, 0x18}, {0x03}, {0x23, 0x01},
			{0x53, 0x02, 0x18}, {0x00}, {0x33, 0x01},
			{0x53, 0x02, 0x17}, {0x13, 0x11}, {0x03}
		};
		drain(events, 10);
		assert(post_count == 5 && !slots.active);
		assert(posted[0].type == HAKIOS_TOUCH_DOWN && posted[1].type == HAKIOS_TOUCH_MOVE);
		assert(posted[2].type == HAKIOS_TOUCH_UP && posted[2].finger == 0);
		assert(posted[3].type == HAKIOS_TOUCH_DOWN && posted[3].finger == 1);
		assert(posted[4].type == HAKIOS_TOUCH_UP && posted[4].finger == 1);
	} else {
		/* The fifth DOWN would arm input.c's five-finger exit timer. */
		const uint8_t first[][8] = {
			{0x13, 0x01}, {0x13, 0x11}, {0x13, 0x21}, {0x13, 0x31}, {0x53, 0x02, 0x18}
		};
		const uint8_t next[][8] = {{0x13, 0x41}, {0x23, 0x31}};
		drain(first, 5);
		assert(post_count == 4 && slots.active == 0x0f);
		drain(next, 2);
		assert(post_count == 5 && slots.active == 0x0f && posted[4].type == HAKIOS_TOUCH_MOVE);
		drain(next, 1);
		assert(post_count == 6 && slots.active == 0x1f && posted[5].type == HAKIOS_TOUCH_DOWN);
	}
}

static unsigned maps, unmaps, fail_map;
static uint32_t reset_level = 1, enable_level = 1;
static unsigned reset_writes;
static bool stop_on_reset;
static uint8_t address_bytes[4];
static unsigned address_count;

/* Drive the real early-start path. There is only an SPMI observer. Model
 * the other supply through the command DB and one active TCS slot.
 */
#define TEST_RSC 0x18220000UL
#define TEST_TCS (TEST_RSC + 0xd00)
#define TEST_OBSERVER (phone.spmi.observer + 7 * ARB_OBSERVER_CHANNEL)
#define TEST_LDOC1 0x45200
static struct {
	const char *which;
	bool spmi_lock, rpmh_lock, exiting;
	uint32_t tcs[16], reset_cfg, io_cfg;
	uint8_t votes[5];
	unsigned requests, reads, waits[32], wait_count, reset_releases;
	unsigned held_ms, hold_steps, starts_before_failure;
	uint8_t status;
} power;
static _Alignas(struct cmd_db_header) uint8_t database[512];

static bool scenario(const char *which) { return power.which && !strcmp(power.which, which); }
static bool raw_case(void) { return power.which && !strncmp(power.which, "linux_raw_", 10); }
static bool raw6_case(void) { return power.which && !strncmp(power.which, "linux_raw_base", 14); }
static bool pins_case(void) { return power.which && !strncmp(power.which, "linux_pins_", 11); }
static bool ram_case(void) { return power.which && !strncmp(power.which, "linux_pins_ram_", 15); }
static bool pre_case(void) { return power.which && !strncmp(power.which, "linux_pins_pre_", 15); }
/* Linux efdb752c starts with all five GPIOs at CFG=1, IO=0.
 * The existing probe cases separately exercise keeper and 4 mA.
 */
static bool r1_case(void) { return pre_case() && !strncmp(power.which + 15, "r1", 2); }
static unsigned inherited_irq(void)
{
	if (scenario("linux_pins_pre_irqout")) { return CFG_OUTPUT | CFG_DRIVE_MA(6) | PULL_KEEPER; }
	return r1_case() ? PULL_DOWN : PULL_KEEPER;
}
static struct {
	unsigned early_cfg, delay_steps, requested, elapsed;
} pre;
static struct {
	unsigned logs, sleeps, reads, writes;
	uint64_t hash, *due;
} pads;
/* Diagnostic reads are separate from the mandatory STATUS observations.
 * Distinct wire values also catch stale bytes and reversed read order.
 */
static struct {
	unsigned count[3], logs;
	bool active, cancel, denied, timeout;
	uint32_t reply;
} pm;
static bool pm_case(const char *which)
{
	const char *p = power.which ? strstr(power.which, "_pmic_") : NULL;
	return p && !strcmp(p + 6, which);
}
static bool
pm_command(uint32_t value)
{
	static const uint32_t commands[] = {0x08000041, 0x08000080, 0x08000401, 0x08000450};
	static const uint16_t replies[3][4] = {
		{0x7104, 0x03, 0x0708, 0x07}, {0x7104, 0x84, 0x1234, 0x0a}, {0x7104, 0x87, 0x3456, 0xc3}
	};
	if (!pmic_trace.live) { return false; }
	for (unsigned p = 0; p < 3; p++) {
		const struct pmic_sample *row = &pmic_trace.row[p];
		if (!row->sampled || row->end) { continue; }
		assert(fifo_pmic == 1 && power.spmi_lock && !power.rpmh_lock && !stopping && !pm.active);
		assert(!pm.logs && pins_saved && pmic_trace.observer == TEST_OBSERVER);
		assert(power.requests == (p ? 1u : 0u) && power.reads == (p ? 2u : 1u));
		assert(p == 2 ? (pads.sleeps == 2 && power.reset_releases == 4) : (!power.reset_releases && !device.starts));
		unsigned step = pm.count[p]++;
		assert(step < 4 && value == commands[step]);
		pm.active = true;
		pm.reply = 0xdead0000u | replies[p][step];
		if (!step && pm_case("type")) { pm.reply = 0x7105; }
		if (!step && pm_case("subtype")) { pm.reply = 0x7004; }
		pm.denied = p == 1 && pm_case((const char *[]){"deny04","deny08","deny40","deny45"}[step]);
		pm.timeout = pm_case("timeout") && p == 2 && step == 2;
		pm.cancel = step == 1 && ((!p && pm_case("cancel")) || (p == 1 && pm_case("cancelup")));
		return true;
	}
	return false;
}
void hakios_rpmh_lock(void) { assert(!power.rpmh_lock && !power.spmi_lock && !power.exiting); power.rpmh_lock = true; }
void hakios_rpmh_unlock(void) { assert(power.rpmh_lock); power.rpmh_lock = false; }
void hakios_spmi_lock(void) { assert(!power.rpmh_lock && !power.spmi_lock && !power.exiting); power.spmi_lock = true; }
void hakios_spmi_unlock(void)
{
	assert(power.spmi_lock);
	power.spmi_lock = false;
	pm.active = false;
	if (pm.cancel) {
		pm.cancel = false;
		power.exiting = true;
		hakios_ftm5_cepheus_quiesce();
	}
}

/* Observe the actual wire bytes including the command byte before a
 * repeated START. None of the writes may grow into a data or save command.
 * Each row specifies the reset count, command size and response size.
 */
enum probe_step {
	T_R1, T_ID, T_R2, T_SYS, T_LD0, T_LOAD, T_ECHO, T_LD3, T_CRC, T_R3, T_R4,
	T_ON1, T_MASK, T_OFF, T_ON2, T_DRAIN, T_REST, T_MODE, T_GRIP, T_INFO, T_DONE
};
static const struct {
	unsigned resets, command, response;
	uint8_t bytes[6];
} probe_wire[T_DONE] = {
	{1, 1, 8, {0x86}}, {1, 5, 2, {0xfa, 0x20, 0, 0, 0}}, {2, 1, 8, {0x86}},
	{2, 3, 208, {0xa6, 0, 0}}, {2, 3, 4, {0xa6, 0, 0}}, {2, 3, 0, {0xa4, 6, 0x70}},
	{2, 1, 8, {0x86}}, {2, 3, 28, {0xa6, 0, 0}}, {2, 5, 1, {0xfa, 0x20, 0, 0, 0x78}},
	{3, 1, 8, {0x86}}, {4, 1, 8, {0x86}},
	{4, 3, 0, {0xa0, 0, 1}}, {4, 6, 0, {0xa2, 3, 0x20, 0, 0, 1}},
	{4, 3, 0, {0xa0, 0, 0}}, {4, 3, 0, {0xa0, 0, 1}},
	{4, 1, 8, {0x86}}, {4, 1, 24, {0x86}}, {4, 2, 7, {0xc1, 5}},
	{4, 2, 7, {0xc1, 8}}, {4, 3, 56, {0xa6, 0, 0}}
};
static struct {
	unsigned step, sent, got, starts, echoes, r4, nack, packet;
} probe;

/* Inject a virtual half-second console stall only at the R4 READY print.
 * The timestamp in the line must retain the original READY observation.
 */
static struct {
	uint64_t us;
	unsigned prints, after, record, retries, ms;
} ready_spy;

static int
touch_console(const char *format, ...)
{
	char text[400];
	va_list ap;
	va_start(ap, format);
	int length = vsnprintf(text, sizeof(text), format, ap);
	va_end(ap);
	assert(ram_case() && console.irq && !fifo_ramlog && !strcmp(text, console.latest));
	console.sent++;
	/* Model contention only on the last console line before the worker.
	 * Formatting and loader_log_line must still happen in either profile.
	 */
	if (strstr(text, "ftm5: Linux probe ready,")) { console.us += 500000; }
	return length;
}

void
touch_log_line(const char *line)
{
	if (strstr(line, "ftm5: stage=ldo1 ")) {
		assert(!power.spmi_lock && !pmic_trace.live && pm.logs < 3);
		assert((pads.sleeps == 2 || stopping) && strchr(line, '\n'));
		assert(strstr(line, (const char *[]){"phase=before_ldo ", "phase=supplies ", "phase=late "}[pm.logs]));
		pm.logs++;
	} else if (strstr(line, "ftm5: stage=pins ")) {
		assert(pins_case() && !pin_trace.live && (pads.sleeps == 2 || stopping));
		assert(strstr(line, " p12=") && strstr(line, " p84=") && strstr(line, " p55=") &&
		    strstr(line, " p56=") && strstr(line, " p122=") && strchr(line, '\n'));
		pads.logs++;
	} else if (ram_case()) {
		assert(strlen(line) < sizeof(console.latest));
		strcpy(console.latest, line);
		console.saved++;
	}
	if (ready_spy.us && strstr(line, "ftm5: probe R4 READY")) {
		assert(sscanf(line, "ftm5: probe R4 READY record=%u retries=%u ms=%u",
		    &ready_spy.record, &ready_spy.retries, &ready_spy.ms) == 3);
		assert(!ready_spy.prints++);
		ready_spy.after = timing.attempts;
		ready_spy.us += 500000;
		if (scenario("linux_log_printstop")) {
			power.exiting = true;
			hakios_ftm5_cepheus_quiesce();
		}
	}
	loader_log_line(line);
}

/* Exact command boundaries from phone-epapr/serial/events.jsonl, IDs
 * 1..28, including the early FF and empty FIFO reads before each READY.
 * The ordinary worker handles the later IRQ at IDs 29/30 independently.
 */
static const enum probe_step linux_wire[] = {
	T_R2,T_R2,T_R2,T_R2,T_R2,T_SYS,T_LD0,T_LOAD,T_ECHO,T_LD3,T_CRC,
	T_R3,T_R3,T_R3,T_R3,T_R3,T_R4,T_R4,T_R4,T_R4,T_R4,
	T_ON1,T_OFF,T_ON2,T_MODE,T_DRAIN,T_GRIP,T_DRAIN
};

static uint8_t
probe_byte(uint8_t reg)
{
	static const uint8_t sys[208] = {0xa5, 1, 0xff, 1, [16] = 0x60, [20] = 0x37,
	    [28] = 3, 3, 3, [48] = 0x37, 0xf1, [84] = 16, 34};
	static const uint8_t echo[] = {0x43, 1, 0xa4, 6, 0x70, 0x77, 0x88, 0};
	static const uint8_t area[8] = {0x53, 2, 0x18};
	static const uint8_t events[] = {0x43, 1, 0xa0, 0, 1, 0, 0, 3, 0x43, 1, 0xa2, 3, 0x20, 0, 0, 2,
	    0x43, 1, 0xa0, 0, 0, 0, 0, 1, 0x43, 1, 0xa0, 0, 1, 0, 0, 0};
	unsigned i = probe.got++;
	assert(probe.step < T_DONE && probe.sent == probe_wire[probe.step].command);
	assert(i < probe_wire[probe.step].response);
	if (fifo_probe == 2) {
		static const uint8_t mode[] = {0, 0, 0x50, 0x0f, 1, 5, 1};
		static const uint8_t grip[] = {0, 0x0f, 0, 0x96, 0x96, 0x96, 0x96};
		static const uint8_t first[][8] = {{0x43, 5, 1, 0, 0, 0, 0, 1}, {0x43, 1, 0xa0, 0, 1}};
		switch (probe.step) {
		case T_R2: case T_R3: case T_R4: {
			unsigned record = probe.packet - (probe.step == T_R2 ? 0 : probe.step == T_R3 ? 11 : 16);
			if (scenario("linux_f3") && probe.step == T_R3) { return !i ? 0xf3 : 0x21; }
			return record < 2 ? 0xff : record == 4 && !i ? 3 : 0;
		}
		case T_SYS:
			if (raw_case()) {
				/* Synthetic map with sentinels in the intervening fields.
				 * Use the final 68 bytes of the frame buffer for RX strength.
				 */
				static const uint8_t map[] = {0xd0, 0, 1, 1, 0x78, 0x56, 1, 1,
				    0x34, 0x12, 1, 1, 0xbc, 0xff};
				if (raw6_case()) {
					if (i == 150 || i == 151) { return i == 150 ? 0x60 : 0x45; }
					if (i == 158) { return scenario("linux_raw_base_overlap") ? 0x60 : 0xbc; }
					if (i == 159) { return scenario("linux_raw_base_overlap") ? 0x45 : 0x8a; }
				}
				if ((i == 48 && scenario("linux_raw_release")) || (i == 85 && scenario("linux_raw_shape")) ||
				    (i == 28 && scenario("linux_raw_afe"))) { return sys[i] ^ 1; }
				if (i == 156 && scenario("linux_raw_badmap")) { return 0xbe; }
				if (i >= 144 && i < 144 + sizeof(map)) { return map[i - 144]; }
			}
			if ((i == 84 && scenario("linux_tx")) || (i == 85 && scenario("linux_rx")) ||
			    (i == 48 && scenario("linux_release"))) { return sys[i] ^ 1; }
			break;
		case T_LD0: return i == 2 ? 1 : 0;
		case T_LD3:
			if (i == 2) { return scenario("linux_count") ? 1 : 2; }
			if (i == 3) { return 0; }
			break;
		case T_CRC: return scenario("linux_crc") ? 0xc3 : 0xc0;
		case T_MODE: return mode[i];
		case T_GRIP: return grip[i];
		case T_DRAIN: return first[probe.packet == 27][i];
		default: break;
		}
	}
	switch (probe.step) {
	case T_R1: return i ? 0 : 3;
	case T_ID: return i ? 0x39 : 0x36;
	case T_R2: case T_R3: case T_R4:
		if (probe.step == T_R4 && scenario("probe_ready_timeout")) { return 0; }
		if ((probe.step == T_R2 && scenario("probe_r2_f3")) ||
		    (probe.step == T_R3 && scenario("probe_config")) ||
		    (probe.step == T_R4 && (scenario("probe_cx") || scenario("probe_panel")))) {
			return !i ? 0xf3 : i != 1 ? 0 : probe.step == T_R2 ? 6 : probe.step == T_R3 ? 0x21 :
			    scenario("probe_cx") ? 0xa6 : 0x22;
		}
		return i ? 0 : 3;
	case T_SYS:
		if ((i == 0 && scenario("probe_header")) || (i == 17 && scenario("probe_fw")) ||
		    (i == 20 && scenario("probe_cfg")) || (i == 30 && scenario("probe_afe")) ||
		    (i == 55 && scenario("probe_release"))) { return sys[i] ^ 1; }
		return sys[i];
	case T_LD0:
		return i == 3 && scenario("probe_wrap") ? 0xff : sys[i];
	case T_ECHO:
		if (scenario("probe_echo_timeout")) { return i == 4 ? 0x71 : echo[i]; }
		if (scenario("probe_echo_stop")) { return 0; }
		if (scenario("probe_echo_f3")) {
			if (probe.echoes == 0) { return area[i]; }
			if (probe.echoes == 2) { return i ? 0 : 0xf3; }
		}
		return echo[i];
	case T_LD3:
		if (i == 1) { return scenario("probe_unknown_id") ? 0 : 0x70; }
		if (i == 3) { return scenario("probe_wrap") ? 0 : scenario("probe_counter") ? 3 : 2; }
		if (i == 4) { return scenario("probe_ld30") ? 0x30 : scenario("probe_ld32") ? 0x32 : 0; }
		if (i == 20) { return scenario("probe_unknown_vendor") ? 0xdd : 0x48; }
		return i >= 20 ? 0xdd : 0;
	case T_CRC: return scenario("probe_crc") ? 0xc2 : 0xc0;
	case T_DRAIN: return events[i];
	case T_REST: return events[i + 8];
	case T_MODE: case T_GRIP: return 0;
	case T_INFO: return sys[i];
	default: assert(0); return 0;
	}
}

static void
probe_changed(void)
{
	unsigned bytes = device.bytes_in, stops = device.stops;
	changed();
	if (device.bytes_in != bytes) {
		assert(scl_wait_high == (fifo_scl >= 2));
		assert(!stopping && reset_level && enable_level && probe.step < T_DONE);
		assert(power.reset_releases == probe_wire[probe.step].resets);
		assert(probe.sent < probe_wire[probe.step].command);
		assert(device.shift == probe_wire[probe.step].bytes[probe.sent]);
		if (!probe.sent++) {
			probe.starts = device.starts;
			if (scenario("probe_ok")) {
				/* Immediate FIFO reads after R2/R3/R4. After every
				 * READY or LOAD echo there is a separate 2 ms wait.
				 */
				static const unsigned waits[] = {7, 8, 9, 10, 10, 10, 11, 12, 12, 13,
				    15, 16, 16, 16, 17, 18, 18, 18, 18, 18};
				assert(power.wait_count == waits[probe.step]);
			}
		}
	}
	if (device.stops == stops || !probe.sent) { return; }
	assert(probe.sent == probe_wire[probe.step].command && probe.got == probe_wire[probe.step].response);
	assert(device.starts == probe.starts + !!probe.got);
	probe.sent = probe.got = 0;
	if (probe.step == T_R4 && ++probe.r4 < 50 && scenario("probe_ready_timeout")) { return; }
	if (probe.step == T_ECHO) {
		probe.echoes++;
		if ((scenario("probe_echo_timeout") && probe.echoes < 5000) ||
		    (scenario("probe_echo_f3") && probe.echoes < 3) || scenario("probe_echo_stop")) { return; }
	}
	if (fifo_probe == 2) {
		assert(probe.packet < sizeof(linux_wire) / sizeof(*linux_wire));
		unsigned pre_scan = 22 + scenario("linux_log_retry");
		if (probe.step == T_ON1 || probe.step == T_OFF) { assert(power.wait_count == pre_scan); }
		if (probe.step == T_ON2) { assert(power.wait_count == pre_scan + 1 && power.waits[pre_scan] == 50); }
		probe.packet++;
		probe.step = probe.packet == sizeof(linux_wire) / sizeof(*linux_wire) ? T_DONE : linux_wire[probe.packet];
		if (probe.packet + 1 == probe.nack) { device.absent = true; }
		return;
	}
	probe.step++;
	if (probe.step == probe.nack) { device.absent = true; }
}

static void
check_probe(bool success)
{
	bool hidden = scenario("probe_unknown_id") || scenario("probe_unknown_vendor");
	bool ok = scenario("probe_ok") || scenario("probe_retry") || hidden;
	assert(success == ok && stopping == !ok && pins_saved == ok);
	assert(!probe.got && !probe.sent && !slots.gesture_data_pending);
	assert(power.reads == 4 && power.requests == (ok ? 3 : 4));
	assert(!logged("AVDD reasserted") && !logged("sensing ID=") && !logged("vendor=dd"));
	if (ok) {
		const unsigned waits[] = {2, 30000, 1, 9, 10, 50, 2, 2, 10, 2, 10, 2, 10, 2, 10, 2, 50, 10};
		assert(probe.step == T_DONE && power.reset_releases == 4 && probe.echoes == 1 && probe.r4 == 1);
		if (scenario("probe_retry")) {
			assert(logged("probe R2 READY record=1 retries=1"));
		} else {
			assert(power.wait_count == 18 && !memcmp(power.waits, waits, sizeof(waits)));
		}
		assert(logged(hidden ? "count=511->512 vendor=hidden" : "count=511->512 vendor=48"));
		assert(logged("on_count=2 mask5=1 off=1 on_after_off=1") && logged("params SysInfo fw=0060"));
		return;
	}
	assert(probe.step <= T_ON1 && !power.votes[3] && !analog_vote && !logged("MIUI first FIFO"));
	if (probe.nack) {
		assert(probe.step == probe.nack && device.absent);
		if (probe.nack == T_R2) { assert(logged("probe R2 FIFO result=1 attempt=3")); }
	} else if (scenario("probe_ready_timeout")) {
		assert(probe.r4 == 50 && logged("probe R4 timeout records=50"));
	} else if (scenario("probe_echo_timeout")) {
		assert(probe.echoes == 5000 && logged("probe LD2 timeout records=5000"));
	} else if (scenario("probe_echo_stop")) {
		assert(power.exiting && probe.echoes == 17 && probe.step == T_ECHO);
	} else if (scenario("probe_reset_stop")) {
		assert(power.exiting && power.reset_releases == 2 && probe.step == T_R3);
	} else if (scenario("probe_echo_f3")) {
		assert(probe.echoes == 3 && logged("probe LD2 F3"));
	} else if (scenario("probe_crc")) {
		assert(probe.step == T_R3 && logged("code_status=2"));
	} else if (scenario("probe_config") || scenario("probe_panel") || scenario("probe_cx") || scenario("probe_r2_f3")) {
		assert(logged(" F3 subtype="));
	} else if (scenario("probe_counter") || scenario("probe_wrap") || scenario("probe_ld30") || scenario("probe_ld32")) {
		assert(probe.step == T_CRC && logged("probe LD3 rejected") && !logged("vendor="));
	} else {
		assert(probe.step == T_LD0 && logged(scenario("probe_header") ? "SYS unavailable" : "SYS mismatch"));
	}
}

/* Only virtualize the poll deadline. The production worker owns the
 * deadline for its entire loop. Expire it after exactly ten 8 ms sleeps.
 */
static unsigned poll_remaining, poll_records;
static uint64_t *poll_due;
static void check_linux_probe(bool success, bool prior_up);

static void
touch_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
	if (raw_case()) {
		assert(interval == 10 && scale == NSEC_PER_SEC);
		*deadline = UINT64_MAX; /* Keep timing active past +20s to detect misattributed A6 traffic. */
		return;
	}
	if (pins_case()) {
		*deadline = UINT64_MAX;
		if (scale == NSEC_PER_MSEC) { assert(interval == 80); return; }
		assert(interval == 10 && scale == NSEC_PER_SEC);
		pads.due = deadline;
		if (!timing.live) { return; }
	}
	if ((scenario("linux_time_irq") || pins_case()) && interval == 10 && scale == NSEC_PER_SEC && timing.live) {
		/* Linux #29/30, one IRQ with an independent 16-byte remainder. */
		static const uint8_t batch[][8] = {
			{0x43, 1, 0xa0, 0, 0, 0, 0, 2}, {0x43, 5, 1, 0, 0, 0, 0, 1}, {0x43, 1, 0xa0, 0, 1}
		};
		assert(probe.packet == 28 && timing.attempts == 28 && !logged("stage=timing"));
		assert(!model.input[122]);
		model.after_write = changed;
		device.read = fifo_byte;
		fifo_size = sizeof(batch);
		fifo = batch;
		if (!pins_case()) { *deadline = 0; } /* Dump after the first IRQ, without waiting 10 seconds. */
		return;
	}
	if (fifo_probe == 2 && scale == NSEC_PER_MSEC) {
		assert(interval == 80 && !poll_remaining && model.input[122] && probe.packet == 28);
		poll_due = deadline;
		poll_remaining = interval;
		*deadline = UINT64_MAX;
		return;
	}
	clock_interval_to_deadline(interval, scale, deadline);
}

static void
linux_poll_sleep(void)
{
	/* First NOEVENT, then the 34 FIFO records of the first real swipe,
	 * phone-epapr/serial/events.jsonl IDs 31..64. Each record has zero
	 * remainder. Space them at synthetic 80 ms intervals with IRQ high.
	 */
	static const uint8_t samples[][8] = {
		{0},
		{0x13, 0x01, 0x73, 0x92, 0x91, 0x00, 0x03, 0x00},
		{0x23, 0x01, 0x72, 0x22, 0x91, 0x00, 0x06, 0x00},
		{0x23, 0x01, 0x6c, 0x62, 0x90, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x67, 0x82, 0x8f, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x61, 0xa2, 0x8e, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x5b, 0xb2, 0x8d, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x56, 0xa2, 0x8c, 0x00, 0x0a, 0x00},
		{0x23, 0x01, 0x52, 0x72, 0x8b, 0x00, 0x0a, 0x00},
		{0x23, 0x01, 0x4d, 0x12, 0x8a, 0x00, 0x0a, 0x00},
		{0x23, 0x01, 0x48, 0x72, 0x88, 0x00, 0x0a, 0x00},
		{0x23, 0x01, 0x43, 0x82, 0x86, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x40, 0xa2, 0x84, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x3e, 0x92, 0x82, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x3d, 0x82, 0x80, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x3d, 0x82, 0x7e, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x3e, 0x72, 0x7c, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x42, 0x72, 0x7a, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x49, 0x72, 0x78, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x4f, 0x22, 0x76, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x57, 0x72, 0x73, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x5f, 0xd2, 0x70, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x68, 0x22, 0x6e, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x70, 0x62, 0x6b, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0x79, 0x62, 0x68, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x83, 0xc2, 0x65, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0x8d, 0xf2, 0x62, 0x00, 0x0b, 0x00},
		{0x23, 0x01, 0x98, 0x62, 0x60, 0x00, 0x09, 0x00},
		{0x23, 0x01, 0xa3, 0x92, 0x5d, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0xae, 0x02, 0x5b, 0x00, 0x08, 0x00},
		{0x23, 0x01, 0xb9, 0xb2, 0x58, 0x00, 0x06, 0x00},
		{0x23, 0x01, 0xc3, 0xe2, 0x55, 0x00, 0x00, 0x00},
		{0x23, 0x01, 0xcb, 0x32, 0x54, 0x00, 0x00, 0x00},
		{0x23, 0x01, 0xd2, 0x82, 0x52, 0x00, 0x00, 0x00},
		{0x33, 0x01, 0xd2, 0x82, 0x52, 0x00, 0x00, 0x00}
	};
	assert(poll_due && poll_remaining >= 8 && model.input[122] && !stopping);
	if (model.after_write == probe_changed) {
		check_linux_probe(true, false);
		model.after_write = changed;
		device.read = fifo_byte;
		fifo_size = FTM5_REPORT_BYTES;
	} else if (fifo_at) {
		assert(fifo_at == FTM5_REPORT_BYTES && poll_remaining == 80);
		if (!poll_records) {
			assert(!post_count && fifo_trace_empty == 1 && fifo_nonempty == 2);
		} else {
			assert(post_count == 1 && posted[0].finger == 0 && fifo_nonempty == poll_records + 2);
			assert(posted[0].type == (poll_records == 1 ? HAKIOS_TOUCH_DOWN :
			    poll_records == 34 ? HAKIOS_TOUCH_UP : HAKIOS_TOUCH_MOVE));
		}
		poll_records++;
		fifo_at = post_count = 0;
	}
	if (scenario("linux_poll80_stop") || poll_records == 35) {
		assert(!slots.active && !slots.gesture_data_pending);
		poll_due = NULL;
		power.exiting = true;
		hakios_ftm5_cepheus_quiesce();
		return;
	}
	fifo = samples + poll_records;
	poll_remaining -= 8;
	if (!poll_remaining) { *poll_due = 0; }
}

static void *
linux_poll_worker(void *arg)
{
	native_thread(arg, 0);
	return NULL;
}

static void
touch_time_ns(uint64_t ticks, uint64_t *ns)
{
	if (console.us) {
		*ns = console.us * NSEC_PER_USEC;
	} else if (ready_spy.us) {
		*ns = ready_spy.us * NSEC_PER_USEC;
	} else if (power.which && !fifo_timing && !fifo_pins) {
		*ns = (uint64_t)power.held_ms * NSEC_PER_MSEC;
	} else {
		absolutetime_to_nanoseconds(ticks, ns);
	}
}

static void
pre_delay(unsigned interval)
{
	assert(!stopping && !power.requests && power.reads == 1 && enable_level);
	assert(reset_level == (r1_case() ? 0u : 3u));
	assert(pins_saved && model.cfg[122] == inherited_irq() && !power.reset_releases);
	assert(!device.starts && !device.stops && !device.bytes_in && !device.bytes_out);
	assert(interval && interval <= 10);
	if (!power.wait_count) {
		assert(interval == 10 && !pre.early_cfg);
		assert(model.cfg[SDA] == (r1_case() ? 1u : 3u) && model.cfg[SCL] == (r1_case() ? 1u : 0x40u));
		power.waits[power.wait_count++] = interval;
		console.us += 1000 * interval;
	} else {
		assert(pre.early_cfg == 2 && model.cfg[SDA] == PULL_UP && model.cfg[SCL] == PULL_UP);
		assert(++pre.delay_steps <= 31);
		pre.requested += interval;
		assert(pre.requested <= 301);
		/* A slow scheduler adds 1ms per full slice. A stopped clock
		 * must still terminate by the bound on total requested sleep.
		 */
		unsigned elapsed = scenario("linux_pins_pre_frozen") ? 0 :
		    interval + (scenario("linux_pins_pre_jitter") && interval == 10);
		pre.elapsed += elapsed;
		console.us += 1000 * elapsed;
	}
	if (scenario("linux_pins_pre_stop84") ||
	    (scenario("linux_pins_pre_stopmid") && pre.requested == 150) ||
	    (scenario("linux_pins_pre_stopend_up") && pre.requested == 301)) {
		power.exiting = true;
		hakios_ftm5_cepheus_quiesce();
	}
}

static void
raw_bus_tick(void);

static void
touch_delay(uint32_t interval, uint32_t scale)
{
	if (!power.which) {
		delay_for_interval(interval, scale);
	} else if (scale == NSEC_PER_MSEC) {
		assert(!power.spmi_lock && !power.rpmh_lock);
		if (pre_case() && !stopping && !power.requests) {
			pre_delay(interval);
			return;
		}
		if (ready_spy.us) { ready_spy.us += interval * 1000; }
		if (console.us) { console.us += interval * 1000; }
		if (raw_case() && interval == 8) { raw_bus_tick(); return; }
		if (pins_case() && interval == 8) {
			/* Change the modeled GPIO externally between the first IRQ and
			 * the 10s snapshot. Keep the high bits to check raw formatting.
			 */
			assert(pads.due && pads.sleeps < 3);
			if (!pads.sleeps) {
				assert(!pads.logs && probe.packet == 28);
				model.input[122] = true;
				model.cfg[122] |= 0x80000000u;
			} else if (pads.sleeps == 1) {
				assert(!pads.logs);
				*pads.due = 0;
			} else {
				assert(!pin_trace.live);
				pads.due = NULL;
				power.exiting = true;
				hakios_ftm5_cepheus_quiesce();
			}
			pads.sleeps++;
			return;
		}
		if (scenario("linux_time_irq") && interval == 8) {
			assert(!timing.live && fifo_at == 24 && logged("stage=timing_end"));
			power.exiting = true;
			hakios_ftm5_cepheus_quiesce();
			return;
		}
		if (fifo_probe == 2 && interval == 8) {
			linux_poll_sleep();
			return;
		}
		if (!stopping && power.requests == 2 && power.reads == 2 && power.status == 0x03) {
			/* Accumulate the bounded waits as one virtual hold. No elapsed
			 * wall time and no change to the expected power sequence.
			 */
			assert(interval && interval <= 10 && !reset_level && !enable_level);
			assert(power.reset_cfg == CFG_OUTPUT && power.io_cfg == CFG_OUTPUT);
			assert(model.cfg[SDA] == CFG_OUTPUT && model.cfg[SCL] == CFG_OUTPUT);
			assert(!model.io[SDA] && !model.io[SCL] && model.cfg[122] == PULL_DOWN);
			power.held_ms += interval;
			power.hold_steps++;
			assert(power.held_ms <= 30000 && power.wait_count < 16);
			if (power.hold_steps == 1) { power.wait_count++; }
			power.waits[power.wait_count - 1] = power.held_ms;
			if (scenario("cycle_stop") || (scenario("cycle_long_stop") && power.held_ms == 12340)) {
				power.exiting = true;
				hakios_ftm5_cepheus_quiesce();
			}
			return;
		}
		if (power.wait_count < 32) {
			power.waits[power.wait_count++] = interval;
		}
		if (!stopping && fifo_probe == 2) {
			if (scenario("linux_log_retry") && timing.attempts == 17 && interval == 2) {
				device.absent = false;
			}
			if (interval == 4) {
				assert(power.reads == 1 && !power.requests && reset_level && enable_level);
				assert(model.cfg[122] == PULL_KEEPER && model.cfg[SDA] == 3 && model.cfg[SCL] == 0x40);
			} else if (interval == 10 && !power.reset_releases) {
				assert(power.requests == 1 && power.reads == 2 && !reset_level && enable_level);
				assert(model.cfg[122] == (inherited_irq() & ~CFG_OUTPUT));
				assert(power.reset_cfg == (r1_case() ? 0x201u : 0x240u));
				assert(model.cfg[SDA] == PULL_UP && model.cfg[SCL] == PULL_UP);
				assert(!device.bytes_in && !device.bytes_out);
			}
			if ((interval == 4 && scenario("linux_stop_io")) ||
			    (interval == 10 && !power.reset_releases && (scenario("linux_stop_r1") ||
			        scenario("linux_time_stop") || scenario("linux_pins_stop") || scenario("linux_pins_pre_r1_stop"))) ||
			    (interval == 50 && (scenario("linux_stop_scan") || scenario("linux_log_stop")))) {
				power.exiting = true;
				hakios_ftm5_cepheus_quiesce();
			}
		}
		if (!stopping && fifo_probe == 1) {
			if (scenario("probe_retry") && device.absent && interval == 2) { device.absent = false; }
			if ((scenario("probe_echo_stop") && probe.echoes == 17) ||
			    (scenario("probe_reset_stop") && probe.step == T_R3 && !reset_level)) {
				power.exiting = true;
				hakios_ftm5_cepheus_quiesce();
			}
		}
		if (!stopping && fifo_cycle == 1 && fifo_power_order == 1 &&
		    power.requests == 3 && power.reads == 3) {
			/* The 1 ms gap is after the LDO vote and before GPIO84.
			 * Both waits are before RESET release or I2C traffic.
			 */
			/* Driving SDA low for discharge can look like START in
			 * the GPIO model. No byte has crossed the bus.
			 */
			assert(!reset_level && !device.bytes_in && !device.bytes_out && !power.reset_releases);
			assert(!enable_level ? interval == 1 : interval == 9);
			if ((interval == 1 && scenario("order_stop_down")) ||
			    (interval == 9 && scenario("order_stop_up"))) {
				power.exiting = true;
				hakios_ftm5_cepheus_quiesce();
			}
		}
		if (interval == 1 && scenario("sensing_off_fail")) {
			device.absent = true;
		}
		if ((interval == 1 && scenario("sensing_stop")) ||
		    (interval == 50 && scenario("miui_stop") && device.writes == 17)) {
			power.starts_before_failure = device.starts;
			power.exiting = true;
			hakios_ftm5_cepheus_quiesce();
		}
	}
}

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t length)
{
	assert(length && (phys == phone.spmi.core || phys == phone.spmi.cnfg || phys == phone.spmi.observer));
	return phys;
}

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t length, unsigned int flags)
{
	if (flags == VM_WIMG_WCOMB) {
		assert(power.which && phys == 0x80000000 && length == round_page(sizeof(database)));
		maps++;
		return (vm_offset_t)database;
	}
	assert((phys & PAGE_MASK) == 0 && (length & PAGE_MASK) == 0 && flags == VM_WIMG_IO);
	return ++maps == fail_map ? 0 : phys;
}

void
ml_io_unmap(vm_offset_t address, vm_size_t length)
{
	assert(address != 0 && length != 0);
	unmaps++;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (wave.live) {
		assert(wave.release && !wave.fall);
		if (address == GPIO_IO(SCL)) {
			if (wave.ns < wave.release + wave.stretch) { return 0; }
			if (!wave.first_high) { wave.first_high = wave.ns; }
			return 1;
		}
		assert(address == GPIO_IO(SDA) && wave.first_high && !wave.sample);
		wave.sample = wave.ns;
		return 1;
	}
	if (pins_case()) { pads.reads++; }
	if (power.which) {
		if (address == RESET_REG) { return power.reset_cfg; }
		if (address == VDDIO_ENABLE_REG) { return power.io_cfg; }
		if (address == 0x0c3f000c) { return 0x80000000; }
		if (address == 0x0c3f0010) { return sizeof(database); }
		if (address == phone.spmi.core + ARB_VERSION) { return ARB_VERSION_5; }
		if (address == phone.spmi.core + ARB_FEATURES) { return 8; }
		if (address >= phone.spmi.core + ARB_CHANNEL(0) && address <= phone.spmi.core + ARB_CHANNEL(7)) {
			return address == phone.spmi.core + ARB_CHANNEL(7) && !scenario("cycle_missing") ? 0x54000 : 0;
		}
		if (address == TEST_OBSERVER + CHANNEL_STATUS) {
			assert(power.spmi_lock);
			if (pm.active) { return pm.timeout ? 0 : STATUS_DONE | (pm.denied ? STATUS_DENIED : 0); }
			bool denied = scenario("cycle_unknown") || scenario("linux_unknown") ||
			    (scenario("cycle_abort") && power.reads == 2) ||
			    (scenario("sensing_health") && power.reads == 8);
			return STATUS_DONE | (denied ? STATUS_DENIED : 0);
		}
		if (address == TEST_OBSERVER + OBSERVER_DATA0) {
			assert(power.spmi_lock);
			if (pm.active) { return pm.reply; }
			if (scenario("cycle_long_stuck") && power.reads == 3) { return 0x87; }
			return power.status;
		}
		if (address == TEST_RSC + RSC_DRV_ID) { return 2 << 16; }
		if (address >= TEST_TCS && address < TEST_TCS + sizeof(power.tcs)) {
			assert(power.rpmh_lock || power.exiting);
			if (address == TEST_TCS + TCS_STATUS) {
				if (scenario("order_busy_up") && power.requests == 2 && !stopping) { return 0; }
				if (scenario("sensing_busy") && power.requests == 3 && !stopping) { return 0; }
				if (scenario("cycle_retry") && power.requests == 2 && !power.exiting) { return 0; }
				if (scenario("cycle_retry_down") && power.requests == 1 && !power.exiting) { return 0; }
				if (scenario("cycle_busy") || scenario("linux_busy") || scenario("linux_pins_pre_busy")) { return 0; }
				return 1;
			}
			return power.tcs[(address - TEST_TCS) / 4];
		}
	}
	if (address == RESET_REG || address == VDDIO_ENABLE_REG) {
		return 0x200;
	}
	if (address == RESET_REG + 4) {
		return reset_level;
	}
	if (address == VDDIO_ENABLE_REG + 4) {
		if (scenario("linux_pins_pre_drop") && pre.requested == 301 && !stopping) { return 0; }
		if (scenario("linux_io_fail") && pins_saved && !stopping) { return 0; }
		if (scenario("order_gpio_fail") && power.requests == 3 && !stopping) { return 0; }
		return enable_level;
	}
	/* In the actual Linux trace SDA/SCL read 3/0 at gpio_bus and
	 * before_ldo. Sampling these low inputs must not reject the probe.
	 */
	/* Model the observed IRQ high between reset release and worker IRQ. */
	if (r1_case() && address == IRQ_REG + 4 && power.reset_releases && !timing.worker && !stopping) {
		return 1;
	}
	if (pre_case() && (pins_saved || r1_case()) && !power.requests && !stopping &&
	    (address == GPIO_IO(SDA) || address == GPIO_IO(SCL))) { return 0; }
	i2c_device_looked_at(address);
	return tlmm_model_rd(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (wave.live && address == GPIO_CFG(SCL)) {
		if (value & CFG_OUTPUT) {
			assert(wave.release && !wave.fall);
			wave.fall = wave.ns;
		} else {
			assert(!wave.release);
			wave.release = wave.ns;
		}
	}
	if (pins_case()) {
		pads.writes++;
		pads.hash = ((pads.hash ^ address) * 1099511628211ULL ^ value) * 1099511628211ULL;
	}
	if (power.which) {
		if (address == RESET_REG) { power.reset_cfg = value; return; }
		if (address == RESET_REG + 4) {
			if (fifo_probe == 2 && !stopping) {
				assert(enable_level && power.requests == 1 && power.reads == 2);
				if (!power.reset_releases) { assert(!device.bytes_in && !device.bytes_out); }
			}
			if (value && !stopping) { power.reset_releases++; }
			reset_level = value ? 3 : 0;
			return;
		}
		if (address == VDDIO_ENABLE_REG) { power.io_cfg = value; return; }
		if (address == VDDIO_ENABLE_REG + 4) {
			if (fifo_probe == 2 && !stopping) {
				assert(value == 2 && power.reads == 1 && !power.requests && !power.wait_count);
				assert(reset_level == (r1_case() ? 0u : 3u));
			}
			if (value && !stopping && fifo_cycle == 1) {
				if (fifo_power_order == 1) {
					assert(power.requests == 3 && power.wait_count == 3 && power.waits[2] == 1);
				} else {
					assert(power.requests == 2 && power.wait_count == 2);
				}
			}
			enable_level = value ? 3 : 0;
			return;
		}
		if (address == IRQ_REG || address == IRQ_REG + 4) {
			tlmm_model_wr(address, value);
			if (stopping && scenario("linux_pins_pre_irqout")) {
				assert(address == IRQ_REG + 4 || model.cfg[122] == inherited_irq());
			} else {
				assert(!(model.cfg[122] & CFG_OUTPUT));
			}
			return;
		}
		if (address == TEST_OBSERVER + CHANNEL_COMMAND) {
			if (pm_command(value)) { return; }
			assert(power.spmi_lock && value == (COMMAND_READ | 0x80));
			if (fifo_probe == 2) {
				power.reads++;
				if (power.reads == 2) {
					assert(power.requests == 1 && reset_level && enable_level && model.cfg[122] == inherited_irq());
				}
				return;
			}
			if (++power.reads > 5 && scenario("sensing_health")) {
				assert(power.requests == 4 && !stopping);
			} else if (power.reads == 5 && fifo_sensing) {
				assert(power.requests == 4 && reset_level && enable_level);
				assert(model.cfg[SDA] == PULL_UP && model.cfg[SCL] == PULL_UP);
			} else if (power.reads > 1) {
				assert(!reset_level && power.reset_cfg == CFG_OUTPUT);
				assert(model.cfg[SDA] == CFG_OUTPUT && model.cfg[SCL] == CFG_OUTPUT);
				assert(!model.io[SDA] && !model.io[SCL] && model.cfg[122] == PULL_DOWN);
				assert(power.io_cfg == CFG_OUTPUT && !!enable_level == (power.requests == 3));
			}
			return;
		}
		if (address >= TEST_TCS && address < TEST_TCS + sizeof(power.tcs)) {
			assert(power.rpmh_lock || power.exiting);
			power.tcs[(address - TEST_TCS) / 4] = value;
			if (address == TEST_TCS + TCS_IRQ_CLEAR) {
				power.tcs[TCS_IRQ_STATUS / 4] &= ~value;
			}
			if (address == TEST_TCS + TCS_CONTROL && (value & TCS_CONTROL_TRIGGER)) {
				assert(power.tcs[TCS_CMD_ADDR(0) / 4] == TEST_LDOC1 + 4);
				assert(power.tcs[TCS_CMD_MSGID(0) / 4] == (MSGID_WRITE_4_BYTES | MSGID_RESPONSE));
				assert(power.tcs[TCS_WAIT_FOR_COMPLETION / 4] == 1 && power.tcs[TCS_CMD_ENABLE / 4] == 1);
				assert(power.tcs[TCS_IRQ_ENABLE / 4] == 0x21);
				uint32_t on = power.tcs[TCS_CMD_DATA(0) / 4];
				assert(on <= 1 && power.requests < sizeof(power.votes));
				if (fifo_probe == 2 && !stopping) {
					assert(on && !power.requests && power.reads == 1 && enable_level);
					if (r1_case()) {
						/* External input rose after the supply vote, before R1. */
						assert(!reset_level && power.reset_cfg == PULL_DOWN);
						reset_level = 1;
					}
					assert(reset_level);
					assert(power.wait_count == 1 && power.waits[0] == (pre_case() ? 10 : 4));
					if (pre_case()) {
						assert(pre.early_cfg == 2 && !device.starts && !device.stops);
						assert(pre.elapsed == 301 || (scenario("linux_pins_pre_frozen") && pre.requested == 301));
					}
				}
				if (on && power.requests == 2 && !stopping) {
					assert(!reset_level && power.reads == 3 && !!enable_level == (fifo_power_order != 1));
				}
				power.votes[power.requests++] = on;
				power.status = on ? 0x87 : 0x03;
				if (scenario("linux_no_on")) { power.status = 0x03; }
				if (scenario("cycle_stuck") && power.requests == 2) { power.status = 0x87; }
				if ((scenario("cycle_no_on") || scenario("order_ldo_fail")) && power.requests == 3) {
					power.status = 0x03;
				}
				power.tcs[TCS_IRQ_STATUS / 4] |= 1;
			}
			return;
		}
	}
	if (address == RESET_REG + 4 && fifo_rearm == 2) {
		assert(reset_writes < 2 && value == 2 * reset_writes);
		reset_writes++;
		reset_level = value ? 1 : 0;
		if (stop_on_reset) {
			__atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
		}
		return;
	}
	assert(address == SDA_REG || address == SDA_REG + 4 ||
	    address == SDA_REG + 0x1000 || address == SDA_REG + 0x1004);
	if (pre_case() && !stopping && !power.requests) {
		/* Exactly the two existing GPIO input configurations move earlier. */
		assert(pre.early_cfg < 2 && power.wait_count == 1 && !pre.delay_steps);
		assert(value == PULL_UP && address == GPIO_CFG(pre.early_cfg ? SCL : SDA));
		pre.early_cfg++;
	}
	tlmm_model_wr(address, value);
}

static unsigned grip_starts, grip_stops;

static uint8_t
usb_sensing_byte(uint8_t reg)
{
	assert(reset_level && enable_level && power.status == 0x87);
	/* Two C1 selectors, then the two address bytes following A6. The
	 * model starts the reply at A8 and increments through C2..C8 too.
	 */
	if (device.writes == (fifo_sensing == 2 ? 19 : 14) + 4) {
		static const uint8_t info[56] = {
			[0] = 0xa5, 0x01, [16] = 0x60, 0x01, 0x12, 0xab, [20] = 0x37, 0x02, 0x3e, 0x03, 0xfe, 0xff,
			[28] = 0x03, 0x04, 0x05, [47] = 0xaa, [48] = 0x37, 0xf1, 0, 0x8a, 0x7f, 0x55, 0xfe, 0xff
		};
		unsigned index = reg - 0xa8;
		assert(index < sizeof(info) && device.bytes_out == fifo_at + 8 + 14 + index);
		if (!index && scenario("params_bad_signature")) { return 0x5a; }
		if (index == 1 && scenario("params_bad_type")) { return 0x70; }
		if (index == 55 && scenario("params_stop_info")) {
			__atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
		}
		return info[index];
	}
	if (reg >= 0xc2 && reg <= 0xc8) {
		/* The model increments c1 after the selector. The next byte is
		 * already the first value, not a dummy or a length.
		 */
		const uint8_t mode[] = {1, 0, 0x89, 0x17, 0xfe, 4, 0xff};
		const uint8_t grip[] = {0x90, 8, 7, 0, 6, 0xff, 5};
		unsigned index = reg - 0xc2;
		unsigned command = device.writes - (fifo_sensing == 2 ? 19 : 14);
		assert(command == 1 || command == 2);
		assert(device.bytes_out == fifo_at + 8 + (command - 1) * 7 + index);
		if (command == 2 && index == 6) {
			grip_starts = device.starts;
			grip_stops = device.stops;
		}
		if (index == 6 && (scenario("params_stop") || (command == 2 && scenario("params_stop08")))) {
			__atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
		}
		return command == 1 ? mode[index] : grip[index];
	}
	if (reg == FTM5_FIFO_READ) {
		static const uint8_t echo[][8] = {
			{0x43, 1, 0xa2, 2, 1, 0, 0, 2}, {0x43, 1, 0xa0, 0, 0}, {0x43, 1, 0xa0, 0, 1}
		};
		static const uint8_t gesture[][8] = {
			{0x53, 2, 0x18, 0, 0, 0, 0, 2}, {0x43, 1, 0xa2, 2, 1}, {0x43, 1, 0xa0, 0, 1}
		};
		unsigned at = fifo_at++;
		if (device.writes == 0) {
			assert(power.reset_releases == 1 && at < 8);
			return at == 0 ? 3 : 0;
		}
		if (device.writes == 4) {
			assert(power.reset_releases == 2 && at >= 8 && at < 808);
			if (scenario("sensing_timeout")) { return 0; }
			return at == 8 ? 3 : 0;
		}
		if (fifo_sensing == 2) {
			static const uint8_t miui[][8] = {
				{0x43, 1, 0xa0, 0, 1, 0, 0, 3}, {0x43, 1, 0xa2, 3, 0x20, 0, 0, 2},
				{0x43, 1, 0xa0, 0, 0, 0, 0, 1}, {0x43, 1, 0xa0, 0, 1}
			};
			assert(device.writes == 19 && at >= 16 && at < 48);
			assert(power.wait_count == 13 && power.waits[12] == 10);
			if (scenario("params_pending") && at >= 40) {
				const uint8_t gesture_start[8] = {0x53, 2, 0x18};
				return gesture_start[at - 40];
			}
			if (scenario("miui_mismatch") && at == 30) { return 1; }
			at -= 16;
			return miui[at / 8][at % 8];
		}
		assert(device.writes == 14 && at >= 16 && at < 40);
		if (scenario("sensing_empty")) { return 0; }
		at -= 16;
		return (scenario("sensing_gesture") ? gesture : echo)[at / 8][at % 8];
	}
	if (device.writes == 4) {
		assert(power.reset_releases == 1 && fifo_at == 8 && (reg == 0xfe || reg == 0xff));
	} else {
		assert(device.writes == 8 && power.reset_releases == 2 && fifo_at == 16);
		assert(reg >= 0xfe || reg <= 3);
		if (reg == 0xfe && scenario("sensing_bad_id")) { return 0x35; }
		if (reg == 2) { return 0x60; }
		if (reg == 3 && (scenario("sensing_charger_fail") || scenario("miui_initial_fail"))) {
			power.starts_before_failure = device.starts;
			device.absent = true; /* NACK the next address after ID6. */
		}
	}
	return device.reg[reg];
}

static void
usb_sensing_write(uint8_t reg, uint8_t value)
{
	unsigned at = device.writes;
	unsigned before_params = fifo_sensing == 2 ? 19 : 14;
	if (at >= before_params + 2) {
		assert(fifo_params == 1 && !checking_sensing && !stopping && !slots.gesture_data_pending);
		assert(at < before_params + 4 && reg == 0xa6 + at - (before_params + 2) && value == 0);
		assert(device.bytes_out == fifo_at + 8 + 14);
		if (reg == 0xa7 && scenario("params_nack_info")) {
			device.absent = true;
		}
	} else if (reg == 0xc1) {
		unsigned index = at - (fifo_sensing == 2 ? 19 : 14);
		assert(fifo_params == 1 && !checking_sensing && !stopping && !slots.gesture_data_pending);
		assert(fifo_at == (fifo_sensing == 2 ? 48 : 40));
		assert(index < 2 && value == (index ? 0x08 : 0x05));
		assert(device.bytes_out == fifo_at + 8 + index * 7);
		if ((!index && scenario("params_nack05")) || (index && scenario("params_nack08"))) {
			device.absent = true; /* NACK the read address, after the selector. */
		}
	} else if (at < 8) {
		assert(reg == 0xfa + at % 4 && value == (at % 4 ? 0 : 0x20));
		assert(fifo_at == (at < 4 ? 8 : 16));
	} else if (fifo_sensing == 2) {
		const uint8_t regs[] = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa0, 0xa1, 0xa0, 0xa1};
		const uint8_t values[] = {0, 1, 3, 0x20, 0, 0, 1, 0, 0, 0, 1};
		assert(at < 19 && reg == regs[at - 8] && value == values[at - 8]);
		assert(power.wait_count == (at < 17 ? 11 : 12) && device.bytes_out == 24);
		if ((at == 9 && scenario("miui_mask_fail")) || (at == 14 && scenario("miui_off_fail")) ||
		    (at == 16 && scenario("miui_final_fail"))) {
			power.starts_before_failure = device.starts;
			device.absent = true;
		}
	} else {
		const uint8_t regs[] = {0xa2, 0xa3, 0xa0, 0xa1, 0xa0, 0xa1};
		const uint8_t values[] = {2, 1, 0, 0, 0, 1};
		assert(at < 14 && reg == regs[at - 8] && value == values[at - 8]);
		assert(device.bytes_out == 24); /* READY, ID2, READY, ID6 */
	}
}

static void
check_params(bool success)
{
	bool miui = fifo_sensing == 2;
	bool stop = scenario("params_stop") || scenario("params_stop08") || scenario("params_stop_info");
	bool skip = scenario("params_invalid") || scenario("params_pending");
	bool nack05 = scenario("params_nack05"), nack08 = scenario("params_nack08");
	unsigned attempts = skip ? 0 : (scenario("params_stop") || nack05) ? 1 : 2;
	unsigned completed = attempts - (nack05 || nack08);
	bool info = completed == 2 && !scenario("params_stop08");
	bool info_read = info && !scenario("params_nack_info");
	bool valid = info_read && !stop && !scenario("params_bad_signature") && !scenario("params_bad_type");
	assert(success == !stop && stopping == stop && pins_saved);
	assert(power.requests == 4 && power.reads == 5 && power.reset_releases == 2);
	/* No other message, including any attempt to write back settings. */
	assert(device.writes == (miui ? 19 : 14) + attempts + 2 * info);
	assert(device.bytes_in == (miui ? 29 : 23) + attempts * 2 + 3 * info);
	assert(device.bytes_out == (miui ? 56 : 48) + completed * 7 + 56 * info_read);
	if (completed == 2) {
		/* Count from the final grip byte, before its STOP. The A6 read
		 * must have a repeated START with no intervening STOP.
		 */
		assert(device.starts == grip_starts + 2 * info);
		assert(device.stops == grip_stops + 1 + info);
	}
	assert(logged("params c1 05 read failed result=1") == nack05);
	assert(logged("params c1 08 read failed result=1") == nack08);
	assert(logged("params c1 05 raw=01 00 89 17 fe 04 ff game=1 active=0 up_threshold=137 "
	    "landlock=23 wgh_min=254 wgh_max=4 wgh_step=255") == (completed >= 1));
	assert(logged("params c1 08 grip=90 08 07 00 06 ff 05") == (completed == 2));
	assert(logged("params SysInfo") == (info && !stop));
	assert(logged("params SysInfo read failed result=1") == scenario("params_nack_info"));
	assert(logged("params SysInfo invalid header=5a:01") == scenario("params_bad_signature"));
	assert(logged("params SysInfo invalid header=a5:70") == scenario("params_bad_type"));
	assert(logged("params SysInfo fw=0160 svn_rev=ab12 cfg=0237 cfg_project=033e cx=fffe AFE(cfg/cx/panel)=03/04/05 "
	    "release=37 f1 00 8a 7f 55 fe ff") == valid);
	assert(logged("release=") == valid);
	assert(logged("params skipped") == scenario("params_pending"));
}

static void
check_miui(bool success)
{
	assert(power.reset_releases == 2 && power.held_ms == 30000 && !checking_sensing);
	assert(!memcmp(power.votes, "\1\0\1\1", 4) && !logged("command=a2 02"));
	if (scenario("miui_ok") || scenario("miui_mismatch")) {
		const unsigned waits[] = {2, 30000, 5, 15, 10, 50, 2, 2, 15, 10, 10, 50, 10};
		assert(success && power.wait_count == 13 && !memcmp(power.waits, waits, sizeof(waits)));
		assert(power.requests == 4 && power.reads == 5 && device.writes == 19 && fifo_at == 48);
		assert(logged(scenario("miui_ok") ? "on_count=2 mask5=1 off=1 on_after_off=1" :
		    "on_count=2 mask5=0 off=1 on_after_off=1"));
		return;
	}
	assert(!success && stopping && !pins_saved && fifo_at == 16 && !logged("MIUI first FIFO"));
	assert(power.requests == 5 && !power.votes[4]);
	if (scenario("miui_stop")) {
		assert(power.exiting && device.writes == 17 && device.starts == power.starts_before_failure);
		return;
	}
	/* The failing transfer must be the very last attempt, including after
	 * a failed mask or OFF. Do not retry ON into a partly configured chip.
	 */
	assert(device.starts == power.starts_before_failure + 1);
	if (scenario("miui_initial_fail")) {
		assert(device.writes == 8 && logged("MIUI step=1 result=1"));
	} else if (scenario("miui_mask_fail")) {
		assert(device.writes == 10 && logged("MIUI step=2 result=1"));
	} else if (scenario("miui_off_fail")) {
		assert(device.writes == 15 && logged("MIUI step=3 result=1"));
	} else {
		assert(scenario("miui_final_fail") && device.writes == 17 && logged("MIUI step=4 result=1"));
	}
}

static void
check_sensing(bool success)
{
	assert(power.requests >= 4 && !memcmp(power.votes, "\1\0\1", 3));
	if (success) {
		const unsigned waits[] = {2, 300, 5, 15, 10, 50, 2, 2, 15, 10, 10, 1, 10, 10};
		assert(power.wait_count == 14 && !memcmp(power.waits, waits, sizeof(waits)));
		assert(power.requests == 4 && power.votes[3] && power.reads == 5);
		assert(power.reset_releases == 2 && device.writes == 14 && !checking_sensing);
		assert(logged("sensing ID=36:39 fw=0060") && logged("sensing reset READY attempt=1"));
		if (scenario("sensing_gesture")) {
			assert(fifo_at == 40 && logged("echo charger=0 off=0 on=1"));
		} else if (scenario("sensing_empty")) {
			assert(fifo_at == 24 && logged("echo charger=0 off=0 on=0"));
		} else {
			assert((scenario("sensing_ok") || scenario("sensing_health")) && fifo_at == 40 &&
			    logged("echo charger=1 off=1 on=1"));
		}
		if (scenario("sensing_health")) {
			unsigned writes = model.writes;
			assert(trace_ldo1_observer == TEST_OBSERVER);
			model.input[122] = true;
			power.status = 0x84;
			trace_supply_state();
			assert(logged("power status=84 bit7=1 vddio84=1 reset12=1 irq122=1 rollback_addr=0x45204"));
			power.status = 0x03;
			trace_supply_state();
			assert(logged("power status=03 bit7=0"));
			trace_supply_state(); /* denied */
			assert(logged("status unknown") && power.reads == 8 && power.requests == 4);
			assert(!stopping && model.writes == writes && analog_vote == TEST_LDOC1 + 4);
			power.status = 0x84;
		} else {
			trace_supply_state();
			assert(!trace_ldo1_observer && power.reads == 5);
		}
		return;
	}
	assert(stopping && !pins_saved && !logged("sensing command=a0 00 01"));
	if (scenario("sensing_busy")) {
		assert(device.writes == 4 && power.requests == 4 && !power.votes[3] && power.reset_releases == 1);
	} else if (scenario("sensing_timeout")) {
		assert(device.writes == 4 && fifo_at == 808 && logged("sensing reset READY timeout"));
	} else if (scenario("sensing_bad_id")) {
		assert(device.writes == 8 && !logged("sensing command="));
	} else if (scenario("sensing_charger_fail")) {
		assert(device.writes == 8 && logged("command=a2 02 01 result=1") && !logged("command=a0"));
	} else if (scenario("sensing_off_fail")) {
		assert(device.writes == 10 && logged("command=a0 00 00 result=1"));
	} else {
		assert(scenario("sensing_stop") && device.writes == 10 && !logged("command=a0"));
	}
}

static uint8_t
cycle_byte(uint8_t reg)
{
	assert(reset_level && enable_level && power.status == 0x87);
	if (reg == FTM5_FIFO_READ) {
		assert(!device.writes);
		return fifo_byte(reg);
	}
	assert(fifo_at == 8 && (reg == 0xfe || reg == 0xff));
	return device.reg[reg];
}

static void
check_linux_probe(bool success, bool prior_up)
{
	assert(!power.held_ms && !power.hold_steps && !logged("cycle reset READY"));
	assert(!logged("sensing ID=") && !logged("MIUI step="));
	assert(success == (scenario("linux_ok") || scenario("linux_up") || fifo_poll_ms == 80 || raw_case()));
	if (success) {
		const unsigned waits[] = {4, 10, 10, 2, 2, 2, 2, 2, 10, 2,
		    10, 2, 2, 2, 2, 2, 10, 2, 2, 2, 2, 2, 50};
		assert(power.wait_count == 23 && !memcmp(power.waits, waits, sizeof(waits)));
		assert(power.requests == 1 && power.votes[0] && power.reads == 2 && power.reset_releases == 4);
		assert(!stopping && pins_saved && trace_ldo1_observer == TEST_OBSERVER);
		assert(analog_vote == (prior_up ? 0 : TEST_LDOC1 + 4));
		assert(probe.packet == 28 && probe.step == T_DONE && !probe.sent && !probe.got);
		assert(fifo_nonempty == 2 && logged("probe LD3 count=1->2 vendor=48"));
		assert(logged("Linux C1 05 raw=00 00 50 0f 01 05 01"));
		assert(logged("Linux C1 08 raw=00 0f 00 96 96 96 96"));
		return;
	}
	assert(!pins_saved && !analog_vote && !fifo_nonempty && !logged("Linux C1 05 raw="));
	if (scenario("linux_unknown")) {
		assert(!model.writes && !power.requests && maps == unmaps);
		return;
	}
	assert(stopping);
	if (scenario("linux_busy") || scenario("linux_io_fail") || scenario("linux_stop_io")) {
		assert(!power.requests && !power.reset_releases && !probe.packet);
		return;
	}
	assert(power.requests == (prior_up ? 1u : 2u) && power.votes[0] && !power.votes[1]);
	if (probe.nack) { assert(probe.packet + 1 == probe.nack); }
	else if (scenario("linux_stop_r1") || scenario("linux_no_on")) {
		assert(!probe.packet && !power.reset_releases);
	} else if (scenario("linux_tx") || scenario("linux_rx") || scenario("linux_release")) {
		assert(probe.packet == 6);
	} else if (scenario("linux_count")) { assert(probe.packet == 10); }
	else if (scenario("linux_crc")) { assert(probe.packet == 11); }
	else if (scenario("linux_f3")) { assert(probe.packet == 12); }
	else { assert(scenario("linux_stop_scan") && probe.packet == 23); }
}

static void
check_linux_timing(void)
{
	assert(!timing.live && stopping && !analog_vote && !pins_saved);
	assert(logged("stage=reset id=1") && logged("stage=timing_end worker_us="));
	if (scenario("linux_time_stop")) {
		assert(power.exiting && !timing.attempts && !timing.worker && !timing.reset[0].high);
		assert(!logged("stage=reset id=2") && !logged("stage=timing id="));
		return;
	}
	unsigned init = scenario("linux_time_nack") ? 27 : 28;
	assert(timing.seen[TIME_INIT] == init && logged("stage=reset id=4"));
	for (unsigned i = 0; i < timing.count; ++i) {
		const struct timed_transfer *t = &timing.bus[i];
		assert(t->id == i + 1 && t->begin && t->end >= t->begin);
		if (i) { assert(t->begin >= timing.bus[i - 1].end); }
		if (i < init) {
			unsigned n = linux_wire[i];
			assert(t->source == TIME_INIT && !t->sample && t->opcode == probe_wire[n].bytes[0]);
			assert(t->tx_len == probe_wire[n].command && t->rx_len == probe_wire[n].response);
			assert(t->result == (probe.nack == i + 1 ? BUS_NACK : BUS_OK));
		} else {
			assert(t->sample >= timing.worker && t->begin >= t->sample && t->opcode == 0x86);
			assert(t->tx_len == 1 && t->result == BUS_OK);
		}
	}
	assert(timing.reset[0].high >= timing.reset[0].low && timing.reset[1].low >= timing.reset[0].high);
	for (unsigned i = 1; i < 4; ++i) {
		unsigned first = i == 1 ? 0 : i == 2 ? 11 : 16;
		assert(timing.reset[i].low && timing.reset[i].high >= timing.reset[i].low);
		assert(timing.bus[first].begin >= timing.reset[i].high);
		if (first) { assert(timing.reset[i].low >= timing.bus[first - 1].end); }
	}
	if (scenario("linux_time_nack")) {
		assert(!timing.worker && timing.count == 27 && timing.attempts == 27);
		assert(logged("tx=c1 tx_len=2 rx_len=7 result=1 irq_us=0 poll_us=0"));
	} else if (scenario("linux_time_irq")) {
		assert(timing.worker >= timing.bus[27].end && timing.count == 30 && timing.attempts == 30);
		assert(timing.seen[TIME_IRQ] == 2 && !timing.seen[TIME_POLL]);
		assert(timing.bus[28].sample == timing.bus[29].sample);
		assert(timing.bus[28].rx_len == 8 && timing.bus[29].rx_len == 16);
		assert(logged("recorded=30 attempts=30 init=28 irq=2 poll=0"));
	} else {
		assert(scenario("linux_time_poll") && timing.count == 28 + TIMED_POLL && timing.attempts == 63);
		assert(timing.seen[TIME_POLL] == 35 && !timing.seen[TIME_IRQ]);
		assert(logged("recorded=32 attempts=63 init=28 irq=0 poll=35"));
	}
}

static void
check_linux_log(bool success)
{
	unsigned retry = scenario("linux_log_retry");
	unsigned ready = 20 + retry;
	bool immediate = scenario("linux_log_inline");
	unsigned attempted = scenario("linux_log_stop") ? 23 : scenario("linux_log_nack") ? 27 : 28 + retry;
	assert(ready_spy.prints == 1 && !deferred_r4.record && ready_spy.record == 5 && ready_spy.retries == retry);
	assert(timing.attempts == attempted && timing.count == attempted);
	assert(ready_spy.after == (immediate ? 21 : attempted));
	assert(ready_spy.ms == timing.bus[ready].end / 1000 + 2);
	assert(timing.bus[ready + 1].opcode == 0xa0);
	uint64_t gap = timing.bus[ready + 1].begin - timing.bus[ready].end;
	assert(gap == (immediate ? 502000u : 2000u));
	printf("R4 READY to ON gap=%llu us, log after attempt %u, original ms=%u, retries=%u\n",
	    (unsigned long long)gap, ready_spy.after, ready_spy.ms, retry);
	if (scenario("linux_log_stop") || scenario("linux_log_nack") || scenario("linux_log_printstop")) {
		assert(!success && !pins_saved && !analog_vote && stopping);
		assert(power.requests == 2 && power.votes[0] && !power.votes[1]);
	} else {
		assert(success && !stopping && probe.packet == 28 && probe.step == T_DONE);
		assert(power.requests == 1 && power.votes[0] && power.reset_releases == 4);
		assert(timing.bus[attempted - 1].opcode == 0x86 && fifo_nonempty == 2);
		assert(ready_spy.us - timing.bus[attempted - 1].end == (immediate ? 0u : 500000u));
	}
}

static void
check_linux_pins(void)
{
	assert(!pin_trace.live && !pins_saved && !analog_vote && stopping && !pads.due);
	printf("pins MMIO reads=%u writes=%u digest=%016llx rows=%u\n", pads.reads, pads.writes,
	    (unsigned long long)pads.hash, pads.logs);
	if (scenario("linux_pins_off")) {
		assert(!pads.logs && !logged("stage=pins") && device.stops == 30);
		return;
	}
	unsigned valid = 0;
	uint64_t prev = 0;
	const struct pin_sample *row = pin_trace.row;
	for (unsigned i = 0; i < PIN_PHASES; i++) {
		if (!row[i].valid) { continue; }
		assert(row[i].us && row[i].us >= prev);
		prev = row[i].us;
		valid++;
	}
	assert(pads.logs == valid && logged("stage=pins phase=before84") && logged("stage=pins phase=before_ldo"));
	assert(row[PIN_BEFORE84].io[1] == 0 && row[PIN_BEFORE_LDO].io[1] == 3);
	assert(row[PIN_SUPPLIES].cfg[3] == 0x40 && row[PIN_GPIO_BUS].cfg[3] == PULL_UP);
	assert(row[PIN_R1_LOW].io[0] == 0 && row[PIN_R1_LOW].cfg[0] == 0x240);
	assert(row[PIN_R1_LOW].cfg[4] == PULL_KEEPER && logged("p12=00000240/00000000"));
	if (scenario("linux_pins_stop")) {
		assert(valid == 5 && !row[PIN_R1_HIGH].valid && !probe.packet);
		return;
	}
	assert(row[PIN_R1_HIGH].io[0] == 3 && row[PIN_R4_READY].cfg[4] == 0xc3);
	if (scenario("linux_pins_nack") || scenario("linux_pins_ram_nack")) {
		assert(valid == 7 && !row[PIN_SCAN].valid && probe.packet == 26);
		return;
	}
	assert(row[PIN_SCAN].valid && row[PIN_LATE].valid && pads.sleeps == 3);
	assert(logged("p122=800000c3/00000001"));
	if (scenario("linux_pins_solo")) {
		assert(valid == 9 && !row[PIN_IRQ].valid && !timing.attempts && device.stops == 28);
	} else {
		assert(valid == 10 && row[PIN_IRQ].io[4] == 0 && device.stops == 30);
		assert(timing.bus[20].end <= row[PIN_R4_READY].us && row[PIN_R4_READY].us <= timing.bus[21].begin);
		assert(timing.bus[27].end <= row[PIN_SCAN].us && row[PIN_SCAN].us <= timing.worker);
		assert(timing.bus[28].sample <= row[PIN_IRQ].us && row[PIN_IRQ].us <= timing.bus[28].begin);
	}
}

static unsigned raw_tick;
static const unsigned raw_test_base[] = {208, 0x1234, 0x5678, 0xffbc};
static const char *const raw_test_role[] = {"txraw", "rxraw", "txstr", "rxstr"};
static const unsigned raw6_test_base[] = {208, 0x1234, 0x4560, 0x8abc, 0x5678, 0xffbc};
static const char *const raw6_test_role[] = {"txraw", "rxraw", "txbase", "rxbase", "txstr", "rxstr"};

static uint8_t
raw_byte(uint8_t reg)
{
	unsigned at = (uint8_t)(reg - 0xa8), role = (raw_frame.next - 1) % (fifo_raw == 2 ? 6 : 4);
	const unsigned *expected = fifo_raw == 2 ? raw6_test_base : raw_test_base;
	assert(scl_wait_high == (fifo_scl >= 2 || (fifo_scl == 1 && "ABBA"[((raw_frame.next - 1) / 4) % 4] == 'B')));
	assert(raw_frame.reading && raw_frame.live && !slots.gesture_data_pending && model.input[122]);
	assert(((unsigned)device.reg[0xa6] << 8 | device.reg[0xa7]) == expected[role]);
	assert(at < (role & 1 ? 68u : 32u));
	if ((scenario("raw_cancel") || scenario("scl_cancel") || scenario("raw_base_cancel")) && at == 9) {
		__atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
	}
	return at == 0 ? 0x00 : at == 1 ? 0x80 : at == 2 ? 0xff : (uint8_t)(role * 41 + at);
}

static void
start_raw_case(void)
{
	console.us = 1000000;
	console.irq = console.reject = true;
	boot_args = scenario("linux_raw_base_scl3") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=2 ftm5_scl=3" :
	    scenario("linux_raw_base_scl2") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=2 ftm5_scl=2" :
	    raw6_case() ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=2" :
	    scenario("linux_raw_default") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1" :
	    scenario("linux_raw_off") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=0" :
	    scenario("linux_raw_scl0") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=1 ftm5_scl=0" :
	    scenario("linux_raw_scl1") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=1 ftm5_scl=1" :
	    scenario("linux_raw_scl2") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=1 ftm5_scl=2" :
	    scenario("linux_raw_scl2_solo") ? "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_scl=2" :
	    "ftm5_probe=2 ftm5_ramlog=1 ftm5_timing=1 ftm5_raw=1";
	hakios_ftm5_cepheus_init();
	assert(!fake_threads_started && !console.sent && fifo_probe == 2 && fifo_ramlog && fifo_timing);
	assert(fifo_raw == (raw6_case() ? 2 :
	    !(scenario("linux_raw_default") || scenario("linux_raw_off") || scenario("linux_raw_scl2_solo"))));
	assert(fifo_scl == (scenario("linux_raw_base_scl3") ? 3 : scenario("linux_raw_scl1") ? 1 :
	    (scenario("linux_raw_scl2") || scenario("linux_raw_scl2_solo") || scenario("linux_raw_base_scl2")) ? 2 : 0));
	assert(logged("cannot start the native touch thread"));
	console.reject = false;
	model.input[122] = true;
}

/* A full native worker with the 28 actual Linux startup transfers. Advance
 * virtual time at sleep boundaries. No new read command outside a due slot.
 */
static void
raw_bus_tick(void)
{
	static const unsigned times4[] = {19999999, 20000000, 20250000, 20500000, 20750000, 234999999, 235000000};
	static const unsigned times6[] = {19999999, 20000000, 20250000, 20500000, 20750000,
	    21000000, 21250000, 234500000, 234999999, 235000000};
	const unsigned *times = raw6_case() ? times6 : times4;
	unsigned count = raw6_case() ? 6 : 4, last = raw6_case() ? 10 : 7;
	bool nack = scenario("linux_raw_nack");
	bool invalid = scenario("linux_raw_badmap") || scenario("linux_raw_base_overlap");
	bool enabled = fifo_raw && !invalid;
	unsigned tick = raw_tick++;
	unsigned done = tick < 2 ? 0 : tick - 1 - (tick == last);
	assert(tick <= last && timing.live && timing.attempts == 28 && timing.worker && !console.sent);
	assert(scl_wait_high == (fifo_scl >= 2));
	assert(linux_bit_phases == (fifo_scl == 3));
	assert(device.stops == 28 + (nack ? tick >= 2 : enabled ? done : 0));
	assert(raw_frame.samples == (enabled && !nack ? done : 0));
	if (nack) {
		device.absent = tick == 1;
		if (tick >= 2) { assert(!raw_frame.live && !stopping && logged("rc=-5 rawhex=-\n")); }
	}
	if (!tick) {
		check_linux_probe(true, false);
		assert(raw_frame.live == enabled && logged("stage=ss_map") == enabled);
		assert(logged("stage=ss_stop reason=addresses") == invalid);
		if (enabled && raw6_case()) {
			assert(raw_frame.worker == timing.worker &&
			    logged("txraw=00d0 rxraw=1234 txbase=4560 rxbase=8abc txstr=5678 rxstr=ffbc"));
			assert(!memcmp(raw6_test_base, raw_frame.base, sizeof(raw6_test_base)));
		} else if (enabled) {
			assert(raw_frame.worker == timing.worker && logged("txraw=00d0 rxraw=1234 txstr=5678 rxstr=ffbc"));
			assert(!memcmp(raw_test_base, raw_frame.base, sizeof(raw_test_base)));
		}
		printf("startup stops=%u starts=%u in=%u out=%u mmio=%u\n",
		    device.stops, device.starts, device.bytes_in, device.bytes_out, model.writes);
		model.after_write = changed;
		device.read = raw_byte;
		slots.active = 1;
	}
	if (tick < last) {
		console.us = timing.worker + times[tick];
		return;
	}
	assert(!raw_frame.live && logged("stage=ss slot=") == enabled);
	if (enabled && !nack) {
		for (unsigned i = 0; i < done; i++) {
			unsigned slot = (times[i + 1] - 20000000) / 250000, role = slot % count;
			const char *label = raw6_case() ? raw6_test_role[role] : raw_test_role[role];
			unsigned long long t = timing.worker + times[i + 1];
			char expected[320];
			int n = snprintf(expected, sizeof(expected),
			    "stage=ss slot=%u cycle=%u role=%s begin_us=%llu end_us=%llu rc=0 rawhex=0080ff",
			    slot, slot / count, label, t, t);
			for (unsigned j = 3; j < (role & 1 ? 68u : 32u); j++) {
				n += snprintf(expected + n, sizeof(expected) - n, "%02x", (role * 41 + j) & 255);
			}
			if (fifo_scl == 3) { strcat(expected, " bus=C"); }
			else if (fifo_scl) { strcat(expected, (fifo_scl == 2 || i == 4) ? " bus=B" : " bus=A"); }
			strcat(expected, "\n");
			assert(logged(expected));
		}
		assert(logged(raw6_case() ? "stage=ss_stop reason=deadline samples=8 skipped=852" :
		    "stage=ss_stop reason=deadline samples=5 skipped=855"));
	}
	printf("late stops=%u starts=%u in=%u out=%u mmio=%u\n",
	    device.stops, device.starts, device.bytes_in, device.bytes_out, model.writes);
	assert(slots.active == 1 && !post_count && !raw_frame.reading);
	slots.active = 0;
	power.exiting = true;
	hakios_ftm5_cepheus_quiesce();
}

static void
start_ram_case(void)
{
	bool on = scenario("linux_pins_ram_on") || scenario("linux_pins_ram_nack");
	console.us = 1000000;
	console.irq = !scenario("linux_pins_ram_irqoff");
	console.reject = true;
	boot_args = on ? "ftm5_probe=2 ftm5_ramlog=1" :
	    scenario("linux_pins_ram_off") ? "ftm5_probe=2 ftm5_ramlog=0" : "ftm5_probe=2";
	hakios_ftm5_cepheus_init();
	assert(!fake_threads_started && fifo_probe == 2 && fifo_ramlog == on);
	assert(logged("cannot start the native touch thread") && console.saved == 1);
	assert(console.sent == (console.irq && !on));
	console.reject = false;
}

static void
check_ram_case(void)
{
	bool mirrors = console.irq && !fifo_ramlog;
	assert(console.saved > 20 && console.sent == (mirrors ? console.saved : 0));
	assert(logged("probe R4 READY") && logged("stage=timing_end"));
	if (scenario("linux_pins_ram_nack")) {
		assert(logged("Linux C1/FIFO pair 2 failed") && !timing.worker);
		return;
	}
	assert(logged("Linux probe ready,") && logged("stage=pins phase=late"));
	uint64_t gap = timing.worker - timing.bus[27].end;
	assert(gap == (mirrors ? 500000 : 0));
	printf("ramlog=%d interrupts=%d saved=%u mirrored=%u pins=%u worker_gap=%lluus\n",
	    fifo_ramlog, console.irq, console.saved, console.sent, pads.logs, (unsigned long long)gap);
}

static void
start_pre_case(void)
{
	console.us = 1000000;
	console.reject = true;
	bool pmic = strstr(power.which, "_pmic_") != NULL;
	boot_args = pmic ?
	    "ftm5_probe=2 ftm5_pre_power=1 ftm5_ramlog=1 ftm5_pins=1 ftm5_timing=1 ftm5_poll=80 ftm5_defer_ready=1 ftm5_pmic=1" :
	    "ftm5_probe=2 ftm5_pre_power=1 ftm5_ramlog=1 ftm5_pins=1 ftm5_timing=1 ftm5_poll=80 ftm5_defer_ready=1";
	hakios_ftm5_cepheus_init();
	assert(fifo_pmic == pmic);
	assert(!fake_threads_started && logged("cannot start the native touch thread"));
	assert(fifo_probe == 2 && fifo_pre_power == 1 && fifo_ramlog && fifo_pins == 1 && fifo_timing == 1);
	assert(fifo_defer_ready == 1 && fifo_poll_ms == 80);
	console.reject = false;
}

static void
check_pmic(void)
{
	static const uint8_t bytes[3][6] = {
		{4, 0x71, 3, 8, 7, 7}, {4, 0x71, 0x84, 0x34, 0x12, 0x0a}, {4, 0x71, 0x87, 0x56, 0x34, 0xc3}
	};
	unsigned rows = pm_case("cancel") ? 1 : (pm_case("cancelup") || pm_case("nack")) ? 2 : 3;
	assert(pm.logs == rows && !pmic_trace.live && !pm.active && !power.spmi_lock);
	assert(stopping && !pins_saved && !analog_vote && !pads.due);
	printf("pmic rows=%u groups=%u/%u/%u regular=%u MMIO writes=%u\n",
	    pm.logs, pm.count[0], pm.count[1], pm.count[2], power.reads, pads.writes);
	for (unsigned i = 0; i < 3; i++) {
		const struct pmic_sample *s = &pmic_trace.row[i];
		if (i >= rows) { assert(!s->sampled && !pm.count[i]); continue; }
		assert(s->sampled && s->us && s->end >= s->us);
		assert(!i || s->us >= pmic_trace.row[i - 1].end);
		uint8_t raw[6];
		memcpy(raw, bytes[i], sizeof(raw));
		unsigned good = 4;
		int rc = 0;
		if (pm_case("type") || pm_case("subtype")) {
			good = 1;
			rc = -19;
			if (pm_case("type")) { raw[0] = 5; } else { raw[1] = 0x70; }
		} else if ((!i && pm_case("cancel")) || (i == 1 && pm_case("cancelup"))) {
			good = 2;
			rc = -125;
		} else if (i == 1 && strstr(power.which, "_pmic_deny")) {
			good = pm_case("deny04") ? 0 : pm_case("deny08") ? 1 : pm_case("deny40") ? 2 : 3;
			rc = -5;
		} else if (i == 2 && pm_case("timeout")) {
			good = 2;
			rc = -5;
		}
		assert(pm.count[i] == good + (rc == -5));
		assert(s->rc == rc && s->valid == (1u << good) - 1);
		unsigned n = (const unsigned[]){0, 2, 3, 5, 6}[good];
		memset(raw + n, 0, sizeof(raw) - n);
		assert(!memcmp(s->bytes, raw, sizeof(raw)));
		char text[128];
		snprintf(text, sizeof(text), "rc=%d valid=%u type=%02x subtype=%02x status=%02x v0=%02x v1=%02x mode=%02x",
		    rc, s->valid, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]);
		assert(logged(text));
	}
	if (pm_case("cancel") || pm_case("cancelup")) {
		assert(!device.starts && !device.stops && !power.reset_releases && power.exiting);
		assert(power.requests == (pm_case("cancel") ? 0u : 2u) && power.reads == rows);
	} else if (pm_case("solo")) {
		assert(!pin_trace.live && !pads.logs && !timing.attempts && !fifo_trace_limit);
		assert(power.reads == 2 && power.requests == 2 && probe.packet == 28 && device.stops == 28);
	}
}

static void
check_linux_r1_rows(const struct pin_sample *row)
{
	/* Compare the complete Linux07 pin tuples. Fields are sampled in
	 * RESET12, VDDIO84, SDA55, SCL56, IRQ122 order. Wait durations vary.
	 */
	static const struct {
		unsigned phase;
		uint32_t cfg[5], io[5];
	} rows[] = {
		{PIN_BEFORE84,   {1, 1, 1, 1, 1},         {0, 0, 0, 0, 0}},
		{PIN_GPIO_BUS,   {1, 0x201, 3, 3, 1},     {0, 3, 0, 0, 0}},
		{PIN_BEFORE_LDO, {1, 0x201, 3, 3, 1},     {0, 3, 0, 0, 0}},
		{PIN_SUPPLIES,   {1, 0x201, 3, 3, 1},     {1, 3, 1, 1, 0}},
		{PIN_R1_LOW,     {0x201, 0x201, 3, 3, 1}, {0, 3, 1, 1, 0}},
		{PIN_R1_HIGH,    {0x2c3, 0x201, 3, 3, 0xc3}, {3, 3, 1, 1, 1}}
	};
	unsigned n = scenario("linux_pins_pre_r1_stop") ? 5 : 6;
	for (unsigned i = 0; i < n; i++) {
		const struct pin_sample *s = &row[rows[i].phase];
		assert(s->valid && !memcmp(s->cfg, rows[i].cfg, sizeof(rows[i].cfg)));
		assert(!memcmp(s->io, rows[i].io, sizeof(rows[i].io)));
	}
	assert(logged("p12=00000201/00000000") && logged("p122=00000001/00000000"));
}

static void
check_pre_case(bool prior_up)
{
	const struct pin_sample *row = pin_trace.row;
	assert(!pin_trace.live && !pins_saved && !analog_vote && stopping && !pads.due);
	printf("pre cfg=%u steps=%u requested=%u elapsed=%u votes=%u rows=%u MMIO writes=%u digest=%016llx\n",
	    pre.early_cfg, pre.delay_steps, pre.requested, pre.elapsed, power.requests, pads.logs,
	    pads.writes, (unsigned long long)pads.hash);
	assert(row[PIN_BEFORE84].valid && !timing.live);
	if (!power.requests) {
		assert(!device.starts && !device.stops && !device.bytes_in && !device.bytes_out);
		assert(!probe.packet && !power.reset_releases && !row[PIN_SUPPLIES].valid);
		if (scenario("linux_pins_pre_stop84")) {
			assert(power.exiting && !pre.early_cfg && !pre.delay_steps && pads.logs == 1);
		} else if (scenario("linux_pins_pre_busy")) {
			assert(logged(RPMH_SAYS_BUSY) && pads.logs == 3 && pre.requested == 301);
		} else {
			assert(pads.logs == 2 && row[PIN_GPIO_BUS].valid && !row[PIN_BEFORE_LDO].valid);
			if (scenario("linux_pins_pre_drop")) {
				assert(pre.requested == 301 && logged("GPIO84 low before LDO1"));
			} else {
				assert(power.exiting && pre.requested == (prior_up ? 301 : 150));
			}
		}
		return;
	}
	assert(power.requests == (prior_up ? 1u : 2u) && power.votes[0] && !power.votes[1]);
	assert(row[PIN_GPIO_BUS].us - row[PIN_BEFORE84].us == 10000);
	assert(row[PIN_BEFORE_LDO].us - row[PIN_GPIO_BUS].us == pre.elapsed * 1000ULL);
	assert(row[PIN_BEFORE_LDO].us <= row[PIN_SUPPLIES].us);
	for (unsigned p = 2; p < 4; p++) {
		assert(row[PIN_GPIO_BUS].cfg[p] == PULL_UP && !row[PIN_GPIO_BUS].io[p]);
		assert(row[PIN_BEFORE_LDO].cfg[p] == PULL_UP && !row[PIN_BEFORE_LDO].io[p]);
		assert(row[PIN_SUPPLIES].cfg[p] == PULL_UP && (row[PIN_SUPPLIES].io[p] & 1));
	}
	if (r1_case()) { check_linux_r1_rows(row); }
	assert(row[PIN_R1_LOW].cfg[0] == (r1_case() ? 0x201u : 0x240u));
	assert(row[PIN_R1_LOW].cfg[4] == (inherited_irq() & ~CFG_OUTPUT));
	if (scenario("linux_pins_pre_r1_stop")) {
		assert(power.exiting && !power.reset_releases && !probe.packet && !device.starts && !device.stops);
		assert(pads.logs == 5 && !row[PIN_R1_HIGH].valid);
		return;
	}
	assert(row[PIN_R1_HIGH].us - row[PIN_R1_LOW].us == 10000);
	assert(pre.requested == (scenario("linux_pins_pre_jitter") ? 274u : 301u));
	assert(pre.delay_steps == (scenario("linux_pins_pre_jitter") ? 28u : 31u));
	assert(power.reset_releases == 4);
	if (scenario("linux_pins_pre_nack") || scenario("linux_pins_pre_r1_nack") || pm_case("nack")) {
		assert(power.reads == 2);
		assert(pads.logs == 7 && !timing.worker && probe.packet == 26 && !row[PIN_SCAN].valid);
	} else {
		assert(power.reads == 3 && logged("power status=87 bit7=1")); /* Includes 10s health. */
		assert(pads.logs == 10 && probe.packet == 28 && timing.attempts == 30 && device.stops == 30);
		assert(row[PIN_IRQ].valid && row[PIN_LATE].valid && logged("Linux probe ready,"));
	}
}

static void
test_cycle(const char *which)
{
	static const uint8_t ready[][8] = {{0x03}};
	static const uint8_t empty[50][8] = {{0}};
	power.which = which;
	const uint32_t previous_cfg = r1_case() ? PULL_DOWN : CFG_OUTPUT | CFG_DRIVE_MA(4);
	struct cmd_db_header *db = (struct cmd_db_header *)database;
	struct cmd_db_entry *entry = (struct cmd_db_entry *)db->data;
	memcpy(db->magic, "\xdb\x30\x03\x0c", 4);
	db->slave[0].id = CMD_DB_VRM;
	db->slave[0].count = 1;
	memcpy(entry->id, "ldoc1", 5);
	entry->address = TEST_LDOC1;
	phone.spmi.core = 0x0c400000;
	phone.spmi.cnfg = 0x0c500000;
	phone.spmi.observer = 0x0e600000;
	bool linux_profile = !strncmp(which, "linux_", 6);
	bool linux_time = !strncmp(which, "linux_time_", 11);
	bool linux_log = !strncmp(which, "linux_log_", 10);
	bool linux_poll = scenario("linux_poll80") || scenario("linux_poll80_stop") || scenario("linux_time_poll");
	bool full_probe = !strncmp(which, "probe_", 6);
	bool order = !strncmp(which, "order_", 6) || full_probe;
	bool params = !strncmp(which, "params_", 7) || scenario("order_params") || full_probe;
	bool sensing = !strncmp(which, "sensing_", 8) || scenario("params_sensing");
	bool miui = !strncmp(which, "miui_", 5) || (params && !sensing && !scenario("params_no_profile"));
	bool normal = scenario("cycle_default") || scenario("sensing_alone") || scenario("miui_alone") ||
	    scenario("params_no_cycle") || scenario("order_alone");
	if (order) { fifo_power_order = scenario("order_invalid") ? 2 : 1; }
	if (params) { fifo_params = scenario("params_invalid") ? 2 : 1; }
	bool prior_up = scenario("cycle_up") || scenario("cycle_abort") || scenario("cycle_stop") || scenario("cycle_retry") ||
	    scenario("cycle_long_stop") || normal || scenario("order_up") || scenario("order_busy_up") ||
	    scenario("order_stop_up") || scenario("linux_up") || scenario("linux_nack_grip_up") ||
	    scenario("linux_pins_pre_up") || scenario("linux_pins_pre_stopend_up");
	if (!strncmp(which, "cycle_long", 10) || miui) { fifo_off_ms = 30000; }
	if (scenario("cycle_invalid")) { fifo_off_ms = 30001; }
	power.status = prior_up ? 0x87 : 0x03;
	power.tcs[TCS_IRQ_ENABLE / 4] = 0x20;
	power.reset_cfg = power.io_cfg = previous_cfg;
	model.cfg[122] = inherited_irq();
	if (r1_case()) {
		model.cfg[SDA] = model.cfg[SCL] = PULL_DOWN;
		model.io[SDA] = model.io[SCL] = 0;
	}
	uint32_t initial_enable = (order || linux_profile) && !prior_up ? 0 : 3;
	enable_level = initial_enable;
	reset_level = r1_case() ? 0 : 3;
	device.written = NULL;
	device.read = cycle_byte;
	device.streams = true;
	device.stream_register = FTM5_FIFO_READ;
	fifo = scenario("cycle_timeout") ? empty : ready;
	fifo_size = scenario("cycle_timeout") ? sizeof(empty) : sizeof(ready);
	if (sensing || miui) {
		fifo_sensing = miui ? 2 : 1;
		if (scenario("sensing_health")) { fifo_trace_limit = 96; }
		device.read = usb_sensing_byte;
		device.written = usb_sensing_write;
	}
	if (normal) {
		device.read = NULL;
		device.written = NULL;
	} else if (linux_profile) {
		if (raw_case()) { start_raw_case(); }
		if (ram_case()) { start_ram_case(); }
		if (pre_case()) { start_pre_case(); }
		fifo_probe = 2;
		fifo_trace_limit = 96;
		if (linux_time) { fifo_timing = 1; }
		if (pm_case("solo")) {
			console.us = 1000000;
			fifo_pmic = 1;
			fifo_trace_limit = 0;
			model.input[122] = true;
		} else if (pins_case()) {
			fifo_pins = !scenario("linux_pins_off");
			if (scenario("linux_pins_solo")) {
				fifo_trace_limit = 0;
				model.input[122] = true;
			} else {
				fifo_poll_ms = 80;
				fifo_timing = fifo_defer_ready = 1;
			}
			if (scenario("linux_pins_nack") || scenario("linux_pins_ram_nack") ||
			    scenario("linux_pins_pre_nack") || scenario("linux_pins_pre_r1_nack") ||
			    pm_case("nack")) { probe.nack = 27; }
		}
		if (linux_log) {
			fifo_timing = 1;
			timing.live = true;
			fifo_poll_ms = 80;
			fifo_defer_ready = !scenario("linux_log_inline");
			ready_spy.us = 1000000;
			if (scenario("linux_log_retry")) { probe.nack = 17; }
			if (scenario("linux_log_nack")) { probe.nack = 27; }
		}
		if (linux_poll) {
			fifo_poll_ms = 80;
			model.input[122] = true;
		}
		assert(!linux_probe_conflict() && !stock_probe_enabled());
		model.after_write = probe_changed;
		device.read = probe_byte;
		probe.step = T_R2;
		if (scenario("linux_nack_on")) { probe.nack = 22; }
		if (scenario("linux_nack_off")) { probe.nack = 23; }
		if (scenario("linux_nack_final")) { probe.nack = 24; }
		if (scenario("linux_nack_mode")) { probe.nack = 25; }
		if (scenario("linux_nack_fifo1")) { probe.nack = 26; }
		if (scenario("linux_nack_grip_up") || scenario("linux_time_nack")) { probe.nack = 27; }
		if (scenario("linux_nack_fifo2")) { probe.nack = 28; }
	} else {
		fifo_cycle = 1;
	}
	if (full_probe) {
		fifo_probe = 1;
		model.after_write = probe_changed;
		device.read = probe_byte;
		device.written = NULL;
		if (scenario("probe_nack_r2") || scenario("probe_retry")) { probe.nack = T_R2; }
		if (scenario("probe_nack_sys")) { probe.nack = T_SYS; }
		if (scenario("probe_nack_ld0")) { probe.nack = T_LD0; }
		if (scenario("probe_nack_load")) { probe.nack = T_LOAD; }
		if (scenario("probe_nack_echo")) { probe.nack = T_ECHO; }
		if (scenario("probe_nack_ld3")) { probe.nack = T_LD3; }
		if (scenario("probe_nack_crc")) { probe.nack = T_CRC; }
	}
	bool success = false;
	if (linux_poll || linux_time || pins_case() || raw_case()) {
		pthread_t thread;
		assert(!pthread_create(&thread, NULL, linux_poll_worker, NULL));
		assert(!pthread_join(thread, NULL));
		assert(!hakios_bench_fifo_after);
	} else {
		success = start_native();
	}
	if (!params || !sensing_profile_enabled()) { assert(!logged("ftm5: params")); }
	if (linux_time) { check_linux_timing(); }
	else if (!linux_log && !pins_case() && !raw_case()) { assert(!timing.attempts && !logged("stage=timing")); }
	if (raw_case()) {
		bool reject = scenario("linux_raw_release") || scenario("linux_raw_shape") || scenario("linux_raw_afe");
		assert(!console.sent && !raw_frame.live && stopping && !analog_vote && !pins_saved);
		assert(power.requests == 2 && power.votes[0] && !power.votes[1]);
		assert(probe.packet == (reject ? 6u : 28u) && raw_tick == (reject ? 0u : raw6_case() ? 11u : 8u));
		assert(logged("probe SYS mismatch") == reject && !timing.live);
	} else if (fifo_pmic) {
		check_pmic();
		if (pre_case() && !pm_case("cancel") && !pm_case("cancelup")) { check_pre_case(prior_up); }
	} else if (pre_case()) {
		check_pre_case(prior_up);
	} else if (pins_case()) {
		check_linux_pins();
		if (ram_case()) { check_ram_case(); }
	} else if (linux_poll) {
		assert(stopping && power.exiting && !poll_due && !pins_saved && !analog_vote);
		assert(power.requests == 2 && power.votes[0] && !power.votes[1]);
		assert(poll_records == (scenario("linux_poll80_stop") ? 0u : 35u));
		assert(device.stops == 28 + poll_records && !logged("trace IER"));
	} else if (linux_time) {
		assert(power.requests == 2 && power.votes[0] && !power.votes[1] && !post_count);
	} else if (linux_log) {
		check_linux_log(success);
	} else if (linux_profile) {
		check_linux_probe(success, prior_up);
	} else if (normal) {
		assert(success && !power.requests && !power.reads && !fifo_at && !stopping);
		assert(power.wait_count == 2 && power.waits[0] == 10 && power.waits[1] == 100);
		assert(device.writes == 6 && device.reg[0xa0] == 0 && device.reg[0xa1] == 1);
	} else if (full_probe) {
		check_probe(success);
	} else if (params && (sensing || miui)) {
		check_params(success);
		if (order) {
			const unsigned waits[] = {2, 30000, 1, 9, 10, 50, 2, 2, 15, 10, 10, 50, 10};
			assert(power.wait_count == 13 && !memcmp(power.waits, waits, sizeof(waits)));
			assert(logged("power_order=1") && logged("on_count=2 mask5=1 off=1 on_after_off=1"));
		}
	} else if (sensing) {
		check_sensing(success);
	} else if (miui) {
		check_miui(success);
	} else if (scenario("cycle_long")) {
		const unsigned waits[] = {2, 30000, 5, 15, 10, 50, 2, 2};
		assert(success && power.reads == 4 && power.requests == 3 && !stopping);
		assert(power.held_ms == 30000 && power.hold_steps == 3000 && !memcmp(power.waits, waits, sizeof(waits)));
		assert(logged("cycle hold=30000ms status=03") && logged("elapsed=30000ms ms=30000"));
		assert(logged("cycle ON status=87 vddio84=1 ms=30000") && device.writes == 6);
	} else if (scenario("order_down") || scenario("order_up")) {
		const unsigned waits[] = {2, 300, 1, 9, 10, 50, 2, 2};
		assert(success && power.reads == 4 && power.requests == 3 && !stopping);
		assert(!memcmp(power.waits, waits, sizeof(waits)) && !memcmp(power.votes, "\1\0\1", 3));
		assert(power.reset_releases == 1 && fifo_at == 8 && device.writes == 6);
		assert(logged("power_order=1") && analog_vote == (prior_up ? 0 : TEST_LDOC1 + 4));
	} else if (scenario("cycle_down") || scenario("cycle_up") || scenario("cycle_invalid") || scenario("order_invalid") ||
	    scenario("params_no_profile")) {
		const unsigned waits[] = {2, 300, 5, 15, 10, 50, 2, 2};
		assert(success && power.reads == 4 && power.requests == 3 && !stopping);
		assert(power.held_ms == 300 && power.hold_steps == 30);
		assert(logged("power_order=0"));
		assert(!memcmp(power.waits, waits, sizeof(waits)) && !memcmp(power.votes, "\1\0\1", 3));
		assert(logged("cycle reset READY attempt=1") && fifo_at == 8 && device.writes == 6);
		assert(device.reg[0xa0] == 0 && device.reg[0xa1] == 1);
		assert(model.cfg[SDA] == PULL_UP && model.cfg[SCL] == PULL_UP);
		assert(model.cfg[122] == (PULL_UP | CFG_DRIVE_MA(8)));
	} else {
		assert(!success && !device.writes && !pins_saved);
		if (order) {
			assert(stopping && !power.reset_releases && !device.bytes_in && !device.bytes_out && !analog_vote);
			if (scenario("order_busy_up")) {
				assert(power.requests == 3 && power.reads == 3 && logged(RPMH_SAYS_BUSY));
			} else {
				assert(power.requests == 4 && power.votes[3] == prior_up);
				if (scenario("order_stop_up") || scenario("order_stop_down")) {
					assert(power.exiting && power.reads == 3 && !logged("cycle ON status="));
				} else {
					assert(power.reads == 4 && !power.exiting);
					assert(scenario("order_gpio_fail") ? logged("cycle ON status=87 vddio84=0") :
					    scenario("order_ldo_fail") && logged("cycle ON status=03 vddio84=1"));
				}
			}
		} else if (scenario("cycle_unknown") || scenario("cycle_missing")) {
			assert(!model.writes && !power.requests && maps == unmaps);
		} else if (scenario("cycle_stuck")) {
			assert(power.reads == 102 && power.requests == 2 && logged("waited=500ms"));
		} else if (scenario("cycle_no_on")) {
			assert(power.requests == 4 && logged("cycle ON status=03"));
		} else if (scenario("cycle_busy")) {
			assert(!power.requests && !analog_vote && logged(RPMH_SAYS_BUSY));
		} else if (scenario("cycle_retry")) {
			assert(power.requests == 2 && analog_vote == TEST_LDOC1 + 4 && logged("restore to 1 failed"));
		} else if (scenario("cycle_retry_down")) {
			assert(power.requests == 1 && analog_vote == TEST_LDOC1 + 4 && logged("restore to 0 failed"));
		} else if (scenario("cycle_timeout")) {
			assert(fifo_at == sizeof(empty) && power.requests == 4 && logged("cycle reset READY timeout"));
		} else if (scenario("cycle_long_stop")) {
			assert(stopping && power.held_ms == 12340 && power.reads == 2 && !fifo_at);
			assert(power.requests == 3 && power.votes[2] == 1 && !logged("cycle ON status="));
		} else if (scenario("cycle_long_stuck")) {
			assert(power.held_ms == 30000 && power.reads == 3 && power.requests == 2 && !fifo_at);
			assert(logged("cycle hold=30000ms status=87") && !logged("cycle ON status="));
		} else {
			assert(scenario("cycle_abort") || scenario("cycle_stop"));
			assert(power.reads == 2 && power.requests == 3 && power.votes[2] == 1);
		}
	}
	power.exiting = true;
	hakios_ftm5_cepheus_quiesce();
	trace_supply_state(); /* stopped, including when we cached an observer */
	unsigned writes = model.writes, requests = power.requests;
	hakios_ftm5_cepheus_quiesce();
	assert(writes == model.writes && requests == power.requests);
	assert(!analog_vote && !pins_saved && !device.driven_high && !model.elsewhere && !post_count);
	assert(!power.spmi_lock && !power.rpmh_lock && power.tcs[TCS_IRQ_ENABLE / 4] == 0x20);
	assert(!power.tcs[TCS_WAIT_FOR_COMPLETION / 4] && !power.tcs[TCS_CMD_ENABLE / 4]);
	assert(model.cfg[122] == inherited_irq() && enable_level == initial_enable);
	if (r1_case()) {
		assert(model.cfg[SDA] == 1 && model.cfg[SCL] == 1 && !reset_level);
		assert(!model.io[SDA] && !model.io[SCL]);
	} else {
		assert(model.cfg[SDA] == 3 && model.cfg[SCL] == 0x40 && reset_level == 3);
		assert(model.io[SDA] == 2 && model.io[SCL] == 2);
	}
	assert(power.io_cfg == previous_cfg && power.reset_cfg == previous_cfg);
	if (!scenario("cycle_stuck")) {
		assert(power.status == (prior_up ? 0x87 : 0x03));
	}
}

static uint8_t
rearm_byte(uint8_t reg)
{
	/* The model advances over command addresses. FA + 4 bytes reads
	 * at FE, A6 + 2 bytes at A8. Only FIFO reads use a fixed port.
	 */
	if (reg == FTM5_FIFO_READ) {
		assert(reset_writes == 2);
		return fifo_byte(reg);
	}
	if (device.writes == 8 && reg == 0xfe && device.reg[0xfd] == 0x29) {
		return 0x02;
	}
	if (device.writes == 14 && reg == 0xfe && device.reg[0xfd] == 0x78) {
		return 0x82;
	}
	/* ID and IER each sent four address bytes. The two A6 bytes bring
	 * writes to ten. A 142-byte SysInfo response wraps the model's u8
	 * register number through FE/FF, so distinguish it from FA by command.
	 */
	if (device.writes == 10) {
		static const uint8_t info[142] = {
			[0] = 0xa5, 1, [16] = 0x34, 0x12, [20] = 0x78, 0x56, [24] = 0xbc, 0x9a,
			[28] = 1, 2, 3, 4, [80] = 0x38, 4, 0x24, 9, 16, 34, [140] = 0xc0, 0xfb
		};
		assert(fifo_at == fifo_size && device.reg[0xa6] == 0 && device.reg[0xa7] == 0);
		unsigned index = (uint8_t)(reg - 0xa8);
		assert(index < (fifo_matrix ? sizeof(info) : 86));
		return info[index];
	}
	return device.reg[reg];
}

static void
test_rearm(const char *which)
{
	const uint8_t ready[][8] = {{0xf3, 0x21}, {0x53, 2, 0x18}, {3}, {0x13, 1}, {3}};
	const uint8_t empty[51][8] = {[50] = {0x13, 1}};
	const uint8_t fatal[][8] = {{0xf3, !strcmp(which, "rearm_esd") ? 0xf0 : 0x06}, {3}, {0x13, 1}};
	bool timeout = !strcmp(which, "rearm_timeout");
	bool abort_reset = !strcmp(which, "rearm_esd") || !strcmp(which, "rearm_watchdog");
	stop_on_reset = !strcmp(which, "rearm_stop");
	fifo_rearm = 2;
	sda_reg = SDA_REG;
	reset_pin.map.reg = RESET_REG;
	enable_pin.map.reg = VDDIO_ENABLE_REG;
	irq_pin.map.reg = IRQ_REG;
	device.written = NULL;
	device.read = rearm_byte;
	device.streams = true;
	device.stream_register = FTM5_FIFO_READ;
	fifo = timeout ? empty : abort_reset ? fatal : ready;
	fifo_size = timeout ? sizeof(empty) : abort_reset ? sizeof(fatal) : sizeof(ready);
	trace_rearm();
	assert(!post_count && !slots.gesture_data_pending && !device.driven_high && !model.elsewhere);
	assert(reset_writes == (stop_on_reset ? 1 : 2));
	if (timeout || stop_on_reset || abort_reset) {
		assert(stopping && fifo_at == (timeout ? 50 * 8 : abort_reset ? 8 : 0));
		assert(logged("READY timeout") == timeout);
		assert(logged("fatal reset error") == abort_reset);
		assert(device.writes == 8 && !logged("SysInfo") && !logged("Sense ON"));
	} else {
		assert(logged("reset error 1: f3 21") && logged("READY attempt=5"));
		assert(logged("fw=1234 cfg=5678 cx=9abc AFE(cfg/cx/panel)=01/02/03 protocol=04 screen=1080x2340 tx=16 rx=34"));
		assert(logged("CRC register=82 code_status=2") && logged("Sense ON result=0"));
		assert(device.writes == 16 && device.reg[0xa0] == 0 && device.reg[0xa1] == 1);
		assert((matrix.next != 0) == (fifo_matrix == 1));
	}
	fifo = NULL;
}

static uint8_t
matrix_byte(uint8_t reg)
{
	unsigned address = (device.reg[0xa6] << 8) | device.reg[0xa7];
	assert(address == 0xfbc0 + 68 * matrix.row);
	assert(reg >= 0xa8 && reg < 0xa8 + 68);
	unsigned rx = (reg - 0xa8) / 2;
	int value = (int)(matrix.row * 34 + rx) - 273;
	if (matrix.row == 15 && rx == 33) {
		value = matrix.scans ? 32767 : -32768;
	}
	return (uint8_t)((uint16_t)value >> ((reg & 1) * 8));
}

static void
test_matrix(const char *which)
{
	if (!strcmp(which, "matrix_range")) {
		uint8_t info[142] = {[84] = 16, 34, [140] = 207};
		assert(trace_matrix_base(info) == 0);
		info[140] = 208;
		assert(trace_matrix_base(info) == 208);
		info[141] = 0xfb;
		info[140] = 0xc1;
		assert(trace_matrix_base(info) == 0);
		info[140] = 0xc0;
		assert(trace_matrix_base(info) == 0xfbc0);
		info[84] = 17;
		assert(trace_matrix_base(info) == 0);
		info[84] = 16;
		info[85] = 33;
		assert(trace_matrix_base(info) == 0);
		return;
	}
	fifo_matrix = 1;
	test_rearm("rearm_ready");
	assert(matrix.base == 0xfbc0 && matrix.next > mach_absolute_time());
	device.read = matrix_byte;
	unsigned starts = device.starts;
	model.input[122] = true;
	trace_matrix_row(); /* start delay */
	matrix.next = 1;
	model.input[122] = false;
	trace_matrix_row(); /* FIFO IRQ */
	model.input[122] = true;
	slots.gesture_data_pending = true;
	trace_matrix_row(); /* gesture continuation */
	slots.gesture_data_pending = false;
	assert(device.starts == starts);
	if (!strcmp(which, "matrix_error")) {
		trace_matrix_row();
		assert(matrix.row == 1);
		device.absent = true;
		matrix.next = 1;
		trace_matrix_row();
		assert(!matrix.next && !matrix.scans && !stopping && reset_writes == 2);
		assert(!logged("matrix scan=") && logged("matrix disabled after read error tx=1"));
		return;
	}
	slots.active = 1;
	for (unsigned i = 0; i < 32; i++) {
		matrix.next = 1;
		trace_matrix_row();
		assert(matrix.scans == (i + 1) / 16 && matrix.row == (i + 1) % 16);
	}
	assert(!post_count && slots.active == 1 && !device.driven_high && !model.elsewhere);
	assert(logged("matrix scan=1 min=-32768 max=269 delta=0"));
	assert(logged("matrix scan=2 min=-273 max=32767 delta=65535 tx=15 rx=33 value=32767 baseline=-32768 center=-19/-18/15/16"));
	assert(matrix.next && matrix.baseline[15][33] == -32768);
	matrix.scans = 299;
	matrix.row = 15;
	matrix.next = 1;
	trace_matrix_row();
	assert(!matrix.next && matrix.scans == 300);
}

static void
test_self_range(void)
{
	uint8_t info[158] = {0xa5, 1, [84] = 16, 34, [148] = 0xd0, 0, [156] = 0xbc, 0xff};
	assert(self_frame_addresses(info) && self_frame.tx_base == 208 && self_frame.rx_base == 0xffbc);
	info[156]++;
	assert(!self_frame_addresses(info));
	info[156] = 0xd0;
	info[157] = 0;
	assert(!self_frame_addresses(info)); /* overlap */
	info[148] = 0xe0;
	info[149] = 0xff;
	assert(self_frame_addresses(info) && self_frame.tx_base == 0xffe0 && self_frame.rx_base == 208);
	info[148]++;
	assert(!self_frame_addresses(info));
	info[148] = 0xe0;
	info[156]--;
	assert(!self_frame_addresses(info));
	info[156]++;
	info[0] = 0;
	assert(!self_frame_addresses(info));
	info[0] = 0xa5;
	info[85]++;
	assert(!self_frame_addresses(info));
}

static uint8_t
self_byte(uint8_t reg)
{
	static const uint8_t info[158] = {0xa5, 1, [84] = 16, 34, [148] = 0x34, 0x12, [156] = 0xbc, 0xff};
	unsigned address = (device.reg[0xa6] << 8) | device.reg[0xa7];
	unsigned at = (uint8_t)(reg - 0xa8);
	if (!address) {
		assert(at < sizeof(info));
		return info[at];
	}
	bool tx = address == 0x1234;
	assert(tx || address == 0xffbc);
	assert(at < (tx ? 32 : 68));
	if (tx && at == 31 && !self_frame.scans) {
		if (scenario("ss_error")) { device.absent = true; }
		if (scenario("ss_irq") && device.writes == 4) { model.input[122] = false; }
	}
	int value = tx ? (int)(at / 2) - 8 : 33 - (int)(at / 2);
	if (tx && at < 2) { value = -32768; }
	if (!tx && at >= 66) { value = 32767; }
	if (scenario("ss_long")) { value = -32768; }
	return (uint8_t)((uint16_t)value >> ((at & 1) * 8));
}

static void
test_self_frame(const char *which)
{
	if (!strcmp(which, "ss_range")) {
		test_self_range();
		return;
	}
	power.which = which;
	sda_reg = SDA_REG;
	irq_pin.map.reg = IRQ_REG;
	device.written = NULL;
	device.read = self_byte;
	self_frame.next = 1;
	model.input[122] = false;
	trace_self_frame();
	model.input[122] = true;
	slots.gesture_data_pending = true;
	trace_self_frame();
	slots.gesture_data_pending = false;
	assert(!device.starts);
	trace_self_frame(); /* SysInfo in its own tick */
	assert(device.bytes_out == 158 && self_frame.tx_base == 0x1234 && self_frame.rx_base == 0xffbc);
	if (scenario("ss_stop")) {
		__atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
		trace_self_frame();
		assert(device.bytes_out == 158 && !self_frame.scans);
		return;
	}
	slots.active = 1; /* sampling must remain possible while a finger is held */
	trace_self_frame();
	if (scenario("ss_error")) {
		assert(!self_frame.next && !self_frame.scans && !stopping && slots.active == 1);
		assert(logged("SS disabled after read error address=ffbc") && !logged("SS n="));
		return;
	}
	if (scenario("ss_irq")) {
		assert(device.bytes_out == 158 + 32 && !self_frame.scans && !logged("SS n="));
		model.input[122] = true;
		trace_self_frame(); /* fresh TX and RX */
	}
	assert(self_frame.scans == 1 && self_frame.next > mach_absolute_time() && !stopping);
	unsigned bytes = device.bytes_out;
	assert(bytes == 258 + (scenario("ss_irq") ? 32 : 0));
	assert(!device.driven_high && !model.elsewhere && !post_count && slots.active == 1);
	trace_self_frame();
	assert(device.bytes_out == bytes && self_frame.scans == 1);
	if (scenario("ss_long")) {
		char expected[360] = "tx=";
		for (unsigned i = 0; i < 50; i++) {
			strcat(expected, !i ? "-32768" : i == 16 ? " rx=-32768" : ",-32768");
		}
		assert(logged(expected));
	} else {
		assert(logged("tx=-32768,-7,-6,-5,-4,-3,-2,-1,0,1,2,3,4,5,6,7 rx=33,32,31"));
		assert(logged("4,3,2,1,32767"));
	}
	self_frame.scans = 299;
	self_frame.next = 1;
	trace_self_frame();
	assert(!self_frame.next && self_frame.scans == 300);
}

static void
test_scl_wave(void)
{
	/* A spins 100 times for 5 us plus one 10 ns sample per spin. Use a
	 * stretch beyond both budgets for the timeout case.
	 */
	static const unsigned stretches[] = {0, 2000, 4900, 5000, 7500, 19900, 499900, 502000};
	sda_reg = SDA_REG;
	model.after_write = NULL;
	for (unsigned b = 0; b < 2; b++) {
		scl_wait_high = b;
		for (unsigned i = 0; i < sizeof(stretches) / sizeof(*stretches); i++) {
			unsigned ns = stretches[i];
			model.cfg[SCL] = CFG_OUTPUT | PULL_UP;
			wave = (typeof(wave)){ .live = true, .stretch = ns };
			bool sample = false;
			enum bus_result result = clock_bit(true, false, &sample);
			assert(wave.release >= 5000);
			if (ns > 500000) {
				assert(result == BUS_CLOCK_TIMEOUT && !sample && !wave.first_high && !wave.sample && !wave.fall);
				assert(wave.ns - wave.release >= 500000 && wave.ns - wave.release < 502000);
				continue;
			}
			uint64_t rise = wave.release + ns;
			assert(result == BUS_OK && sample && wave.first_high >= rise && wave.fall >= wave.sample);
			uint64_t high = wave.fall - rise;
			printf("bus=%c stretch_ns=%u rise_to_sample_ns=%llu high_ns=%llu\n",
			    b ? 'B' : 'A', ns, (unsigned long long)(wave.sample - rise), (unsigned long long)high);
			if (b) {
				assert(wave.sample - wave.first_high >= 5000 && high >= 5000 && high < 5100);
			} else if (ns == 4900 || ns == 5000) {
				assert(high < 200);
			} else if (ns == 2000 || ns == 7500) {
				assert(high < 3100);
			} else if (!ns) {
				assert(high >= 5000 && high < 5100);
			}
		}
	}
	wave.live = false;
}

static void
test_scl_slots(const char *which)
{
	static const uint8_t input[][8] = {{0x13, 0x01, 0x73, 0x92, 0x91}, {0x33, 0x01}};
	sda_reg = SDA_REG;
	irq_pin.map.reg = IRQ_REG;
	power.which = which;
	device.written = NULL;
	device.read = raw_byte;
	model.input[122] = true;
	fifo_probe = 2;
	fifo_ramlog = console.irq = raw_frame.live = true;
	fifo_raw = fifo_scl = 1;
	memcpy(raw_frame.base, raw_test_base, sizeof(raw_test_base));
	raw_frame.worker = 1000000;
	if (scenario("scl_abba")) {
		for (unsigned i = 0; i < 32; i++) {
			console.us = 21000000 + 250000 * i;
			bool busy = i == 3 || i == 7 || i == 9;
			unsigned previous = device.stops;
			trace_raw_frame(busy);
			trace_raw_frame(false);
			assert(!scl_wait_high && !raw_frame.reading && raw_frame.next == i + 1);
			assert(device.stops == previous + !busy);
		}
		assert(raw_frame.samples == 29 && device.starts == 58 && !logged("rc=-5"));
		assert(logged("slot=4 cycle=1 role=txraw") && logged("slot=8 cycle=2 role=txraw"));
		assert(logged("slot=12 cycle=3 role=txraw") && logged("slot=16 cycle=4 role=txraw"));
	} else {
		console.us = 22000000; /* slot 4, B */
		if (scenario("scl_nack")) { device.absent = true; }
		if (scenario("scl_timeout")) { device.stretch = 1000000; }
		if (scenario("scl_stop")) { __atomic_store_n(&stopping, true, __ATOMIC_RELEASE); }
		trace_raw_frame(false);
		assert(!scl_wait_high && !raw_frame.reading && !raw_frame.samples);
		if (scenario("scl_stop") || scenario("scl_cancel")) {
			assert(stopping && device.starts == (scenario("scl_stop") ? 0u : 2u));
			assert(!logged("stage=ss slot="));
			return;
		}
		assert(!raw_frame.live && !stopping && logged("rc=-5 rawhex=- bus=B\n"));
		if (scenario("scl_timeout")) {
			assert(device.scl_low && device.stretch_left);
			return;
		}
		device.absent = false;
	}
	assert(!scl_wait_high && !console.sent && !device.driven_high);
	device.read = fifo_byte;
	device.streams = true;
	device.stream_register = FTM5_FIFO_READ;
	drain(input, 2);
	assert(post_count == 2 && posted[0].type == HAKIOS_TOUCH_DOWN && posted[1].type == HAKIOS_TOUCH_UP);
}

static void
test_raw_range(bool six)
{
	static const unsigned offset[] = {144, 152, 148, 156, 150, 158};
	static const unsigned len[] = {32, 68, 32, 68, 32, 68};
	unsigned count = six ? 6 : 4;
	fifo_raw = six ? 2 : 1;
	for (unsigned i = 0; i < count; i++) {
		for (unsigned j = 0; j < count; j++) {
			uint8_t info[208] = {0};
			for (unsigned k = 0; k < count; k++) { info[offset[k] + 1] = 10 + k; }
			unsigned at = offset[i], other = 256 * (10 + j);
			/* Include both ends of each allowed interval. Also check two
			 * byte overlap vs exact adjacency in both directions.
			 */
			unsigned cases[] = {0, 206, 208, 209, 65536 - len[i], 65538 - len[i], 65535,
			    other, other - len[i], other - len[i] + 2, other + len[j] - 2, other + len[j]};
			bool valid[] = {false, false, true, false, true, false, false, false, true, false, false, true};
			for (unsigned c = 0; c < (i == j ? 7u : 12u); c++) {
				info[at] = (uint8_t)cases[c];
				info[at + 1] = (uint8_t)(cases[c] >> 8);
				assert(raw_addresses(info) == valid[c]);
			}
		}
	}
	assert(!device.starts);
}

static void
test_raw_slots(const char *which)
{
	if (!strcmp(which, "raw_range")) { test_raw_range(false); return; }
	if (!strcmp(which, "raw_base_range")) { test_raw_range(true); return; }
	sda_reg = SDA_REG;
	irq_pin.map.reg = IRQ_REG;
	power.which = which;
	device.written = NULL;
	device.read = raw_byte;
	model.input[122] = true;
	fifo_ramlog = console.irq = raw_frame.live = true;
	memcpy(raw_frame.base, raw_test_base, sizeof(raw_test_base));
	raw_frame.worker = 1000000;
	console.us = 21000000;
	if (!strncmp(which, "raw_base_", 9)) {
		fifo_probe = fifo_raw = 2;
		memcpy(raw_frame.base, raw6_test_base, sizeof(raw6_test_base));
		if (scenario("raw_base_early")) {
			fifo_raw_early = 1;
			console.us = raw_frame.worker + 249999;
			trace_raw_frame(false);
			assert(!device.starts && !raw_frame.next);
			console.us++;
			trace_raw_frame(false);
			assert(raw_frame.next == 1 && raw_frame.samples == 1);
			assert(logged("stage=ss slot=0 cycle=0 role=txraw"));
			console.us = raw_frame.worker + 215150000;
			trace_raw_frame(false);
			assert(raw_frame.next == 860 && raw_frame.samples == 2);
			assert(logged("stage=ss slot=859 cycle=143 role=rxraw"));
			console.us = raw_frame.worker + 215250000;
			trace_raw_frame(false);
			assert(!raw_frame.live && raw_frame.samples == 2);
			return;
		}
		console.us += 500000; /* slot 2, txbase */
		if (scenario("raw_base_skip")) {
			trace_raw_frame(true);
			trace_raw_frame(false);
			assert(!device.starts && raw_frame.next == 3);
			slots.active = 1;
			console.us += 250000;
			trace_raw_frame(false);
			assert(device.bytes_in == 3 && device.bytes_out == 68 && raw_frame.samples == 1);
			assert(logged("slot=3 cycle=0 role=rxbase") && !logged("slot=2 cycle=0"));
		} else if (scenario("raw_base_nack")) {
			device.absent = true;
			trace_raw_frame(false);
			assert(!raw_frame.live && !stopping && !raw_frame.samples && logged("role=txbase"));
			assert(logged("rc=-5 rawhex=-\n"));
		} else {
			assert(scenario("raw_base_cancel"));
			trace_raw_frame(false);
			assert(stopping && !raw_frame.samples && !logged("stage=ss slot="));
			console.us += 250000;
			trace_raw_frame(false);
			assert(device.starts == 2 && device.bytes_out == 32);
		}
		assert(!raw_frame.reading && !console.sent && !device.driven_high);
		return;
	}
	if (scenario("raw_skip")) {
		trace_raw_frame(true); /* FIFO already serviced or previous FIFO failure */
		trace_raw_frame(false);
		assert(!device.starts && raw_frame.next == 1);
		console.us += 250000;
		slots.gesture_data_pending = true;
		trace_raw_frame(false);
		slots.gesture_data_pending = false;
		trace_raw_frame(false);
		assert(!device.starts && raw_frame.next == 2);
		console.us += 250000;
		model.input[122] = false;
		trace_raw_frame(false);
		model.input[122] = true;
		trace_raw_frame(false);
		assert(!device.starts && raw_frame.next == 3);
		console.us += 1000000;
		trace_raw_frame(false);
		assert(raw_frame.next == 7 && logged("slot=6 cycle=1 role=txstr"));
		assert(device.stops == 1 && device.starts == 2 && device.bytes_in == 3 && device.bytes_out == 32);
	} else if (scenario("raw_nack")) {
		device.absent = true;
		trace_raw_frame(false);
		assert(!raw_frame.live && !stopping && !raw_frame.samples && logged("rc=-5 rawhex=-\n"));
		device.absent = false;
		unsigned starts = device.starts;
		console.us += 250000;
		if (raw_frame.live) { trace_raw_frame(false); }
		assert(device.starts == starts && !device.bytes_out);
		const uint8_t input[][8] = {{0x13, 0x01, 0x73, 0x92, 0x91}, {0x33, 0x01}};
		device.read = fifo_byte;
		device.streams = true;
		device.stream_register = FTM5_FIFO_READ;
		drain(input, 2);
		assert(post_count == 2 && posted[0].type == HAKIOS_TOUCH_DOWN && posted[1].type == HAKIOS_TOUCH_UP);
	} else if (scenario("raw_reset")) {
		uint8_t ready[8] = {0x03};
		(void)report_event(ready);
		if (raw_frame.live) { trace_raw_frame(false); }
		assert(!raw_frame.live && !device.starts && !stopping && logged("stage=ss_stop reason=reset"));
	} else {
		if (scenario("raw_stop")) { __atomic_store_n(&stopping, true, __ATOMIC_RELEASE); }
		trace_raw_frame(false);
		assert(stopping && !raw_frame.samples && !logged("stage=ss slot="));
		assert(device.starts == (scenario("raw_cancel") ? 2u : 0u));
		unsigned starts = device.starts;
		console.us += 250000;
		trace_raw_frame(false);
		assert(device.starts == starts);
	}
	assert(!raw_frame.reading && !console.sent && !device.driven_high && !model.elsewhere);
}

static void
capture_address(uint8_t reg, uint8_t value)
{
	assert(address_count < sizeof(address_bytes));
	assert(reg == 0xfa + address_count);
	address_bytes[address_count++] = value;
}

int
main(int argc, char **argv)
{
	if (argc != 2) {
		puts("identity mismatch nack stretch timeout rail reset busy alternate egpio unmap board reports gesture gesture_split gesture_nack gesture_nack_pending fifo_partial poll_empty "
		    "rearm_ready rearm_timeout rearm_stop rearm_esd rearm_watchdog matrix_range matrix_rows matrix_error "
		    "cycle_default cycle_down cycle_up cycle_unknown cycle_missing cycle_stuck cycle_no_on cycle_busy cycle_abort "
		    "cycle_stop cycle_retry cycle_retry_down cycle_timeout sensing_alone sensing_ok sensing_empty sensing_gesture "
		    "sensing_charger_fail sensing_off_fail sensing_bad_id sensing_stop sensing_busy sensing_timeout sensing_health "
		    "ss_range ss_values ss_irq ss_error ss_stop ss_long "
		    "cycle_duration cycle_invalid cycle_long cycle_long_stop cycle_long_stuck "
		    "order_alone order_invalid order_down order_up order_busy_up order_stop_down order_stop_up "
		    "order_gpio_fail order_ldo_fail order_params "
		    "linux_guards linux_ok linux_up linux_poll80 linux_poll80_stop linux_unknown linux_busy linux_io_fail linux_no_on "
		    "linux_time_irq linux_time_poll linux_time_nack linux_time_stop linux_time_cap "
		    "linux_log_inline linux_log_defer linux_log_retry linux_log_nack linux_log_stop linux_log_printstop "
		    "linux_pins_off linux_pins_on linux_pins_solo linux_pins_stop linux_pins_nack linux_pins_guard "
		    "linux_pins_ram_on linux_pins_ram_default linux_pins_ram_off linux_pins_ram_irqoff linux_pins_ram_nack linux_ram_guard "
		    "linux_pins_pre_on linux_pins_pre_up linux_pins_pre_jitter linux_pins_pre_frozen linux_pins_pre_stop84 "
		    "linux_pins_pre_stopmid linux_pins_pre_stopend_up linux_pins_pre_drop linux_pins_pre_busy linux_pins_pre_nack linux_pre_guard "
		    "linux_pins_pre_r1 linux_pins_pre_r1_stop linux_pins_pre_r1_nack linux_pins_pre_irqout linux_r1_owners "
		    "linux_pins_pre_r1_pmic_ok linux_pins_pre_r1_pmic_type linux_pins_pre_r1_pmic_subtype "
		    "linux_pins_pre_r1_pmic_deny04 linux_pins_pre_r1_pmic_deny08 linux_pins_pre_r1_pmic_deny40 linux_pins_pre_r1_pmic_deny45 "
		    "linux_pins_pre_r1_pmic_timeout linux_pins_pre_r1_pmic_cancel linux_pins_pre_r1_pmic_cancelup "
		    "linux_pins_pre_r1_pmic_nack linux_pins_pmic_solo linux_pmic_guard "
		    "linux_raw_on linux_raw_off linux_raw_default linux_raw_badmap linux_raw_release linux_raw_shape linux_raw_afe linux_raw_nack "
		    "raw_guard raw_range raw_skip raw_stop raw_cancel raw_nack raw_reset "
		    "linux_raw_base linux_raw_base_scl2 linux_raw_base_scl3 linux_raw_base_overlap raw_base_range raw_base_skip raw_base_nack raw_base_cancel raw_base_early "
		    "linux_raw_scl0 linux_raw_scl1 linux_raw_scl2 linux_raw_scl2_solo "
		    "scl_guard scl_wave scl_abba scl_nack scl_timeout scl_stop scl_cancel "
		    "linux_stop_io linux_stop_r1 linux_stop_scan linux_tx linux_rx linux_release linux_count linux_crc linux_f3 "
		    "linux_nack_on linux_nack_off linux_nack_final linux_nack_mode linux_nack_fifo1 linux_nack_grip_up linux_nack_fifo2 "
		    "probe_guards probe_ok probe_retry probe_header probe_fw probe_cfg probe_afe probe_release "
		    "probe_nack_r2 probe_nack_sys probe_nack_ld0 probe_nack_load probe_nack_echo probe_nack_ld3 probe_nack_crc "
		    "probe_echo_f3 probe_echo_timeout probe_echo_stop probe_reset_stop probe_unknown_id probe_unknown_vendor "
		    "probe_counter probe_wrap probe_ld30 probe_ld32 probe_crc probe_r2_f3 probe_config probe_cx probe_panel "
		    "probe_ready_timeout "
		    "miui_alone miui_ok miui_mismatch miui_initial_fail miui_mask_fail miui_off_fail miui_final_fail miui_stop "
		    "params_no_cycle params_no_profile params_invalid params_sensing params_miui "
		    "params_nack05 params_nack08 params_stop params_pending "
		    "params_bad_signature params_bad_type params_nack_info params_stop08 params_stop_info");
		return argc == 1 ? 0 : 2;
	}
	const char *which = argv[1];
	if (!strcmp(which, "scl_guard")) {
		const char *bad[] = {
			"ftm5_scl=1", "ftm5_scl=2", "ftm5_probe=1 ftm5_scl=2 ftm5_ramlog=1",
			"ftm5_probe=2 ftm5_scl=2", "ftm5_probe=2 ftm5_ramlog=1 ftm5_scl=1",
			"ftm5_probe=2 ftm5_raw=1 ftm5_scl=1", "ftm5_probe=2 ftm5_ramlog=1 ftm5_raw=1 ftm5_scl=4",
			"ftm5_probe=2 ftm5_ramlog=2 ftm5_scl=2", "ftm5_probe=2 ftm5_ramlog=1 ftm5_raw=2 ftm5_scl=1"
		};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_probe = fifo_raw = fifo_scl = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(!fake_threads_started && !power.reads && !scl_wait_high && logged("ftm5_scl=1..3 requires"));
		}
		return 0;
	}
	if (!strcmp(which, "raw_guard")) {
		const char *bad[] = {"ftm5_raw=1", "ftm5_probe=1 ftm5_ramlog=1 ftm5_raw=1",
		    "ftm5_probe=2 ftm5_raw=1", "ftm5_probe=2 ftm5_ramlog=0 ftm5_raw=1",
		    "ftm5_probe=2 ftm5_ramlog=1 ftm5_raw=3", "ftm5_probe=2 ftm5_ramlog=2 ftm5_raw=1",
		    "ftm5_probe=2 ftm5_raw=2", "ftm5_probe=1 ftm5_raw=2 ftm5_ramlog=1"};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_probe = fifo_raw = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(!fake_threads_started && !power.reads && logged("ftm5_raw=1/2 requires ftm5_probe=2 ftm5_ramlog=1"));
		}
		return 0;
	}
	if (!strcmp(which, "linux_pmic_guard")) {
		const char *bad[] = {"ftm5_pmic=1", "ftm5_probe=1 ftm5_pmic=1", "ftm5_probe=2 ftm5_pmic=2"};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_probe = fifo_pmic = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(!fake_threads_started && !power.reads && logged("ftm5_pmic=1 requires ftm5_probe=2"));
		}
		return 0;
	}
	if (!strcmp(which, "linux_pre_guard")) {
		const char *bad[] = {"ftm5_pre_power=1", "ftm5_probe=1 ftm5_pre_power=1", "ftm5_probe=2 ftm5_pre_power=2"};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_probe = fifo_pre_power = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(!fake_threads_started && !power.requests && logged("ftm5_pre_power=1 requires ftm5_probe=2"));
		}
		return 0;
	}
	if (!strcmp(which, "linux_ram_guard")) {
		const char *bad[] = {"ftm5_ramlog=1", "ftm5_probe=1 ftm5_ramlog=1", "ftm5_probe=2 ftm5_ramlog=2"};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_probe = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(!fake_threads_started && !fifo_ramlog && logged("ftm5_ramlog=1 requires ftm5_probe=2"));
		}
		return 0;
	}
	if (!strcmp(which, "linux_pins_guard")) {
		const char *bad[] = {"ftm5_pins=1", "ftm5_probe=1 ftm5_pins=1", "ftm5_probe=2 ftm5_pins=2"};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_pins = fifo_probe = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(!fake_threads_started && logged("ftm5_pins=1 requires ftm5_probe=2"));
		}
		pin_trace.live = true;
		assert(!sample_pins(PIN_BEFORE84) && !pin_trace.row[PIN_BEFORE84].valid);
		return 0;
	}
	if (!strcmp(which, "linux_time_cap")) {
		for (unsigned s = TIME_INIT; s <= TIME_POLL; s++) {
			timing.source = s;
			for (unsigned i = 0; i < 5000; i++) {
				record_transfer(i, i + 1, 0x86, 1, 8, BUS_OK);
			}
		}
		assert(timing.attempts == 15000 && timing.count == TIMED_INIT + TIMED_IRQ + TIMED_POLL);
		assert(timing.bus[TIMED_INIT].id == 5001 && timing.bus[TIMED_INIT + TIMED_IRQ].id == 10001);
		return 0;
	}
	if (!strcmp(which, "linux_guards")) {
		const char *bad[] = {
			"ftm5_probe=2 ftm5_cycle=1", "ftm5_probe=2 ftm5_sensing=2",
			"ftm5_probe=2 ftm5_power_order=1", "ftm5_probe=2 ftm5_off_ms=300",
			"ftm5_probe=2 ftm5_rearm=1", "ftm5_probe=2 ftm5_matrix=2",
			"ftm5_probe=2 ftm5_params=1", "ftm5_probe=2 ftm5_poll=79", "ftm5_probe=2 ftm5_poll=81",
			"ftm5_probe=2 ftm5_timing=2", "ftm5_probe=2 ftm5_defer_ready=2"
		};
		for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
			fifo_cycle = fifo_off_ms = fifo_power_order = fifo_matrix = fifo_params = 0;
			fifo_rearm = fifo_sensing = fifo_poll_ms = fifo_probe = fifo_timing = fifo_defer_ready = 0;
			boot_args = bad[i];
			hakios_ftm5_cepheus_init();
			assert(linux_probe_conflict() && logged("conflicting touch options") && !fake_threads_started);
		}
		return 0;
	}
	if (!strcmp(which, "probe_guards")) {
		assert(!stock_probe_enabled());
		fifo_cycle = fifo_power_order = 1;
		fifo_sensing = 2;
		assert(!stock_probe_enabled());
		fifo_probe = 2;
		assert(!stock_probe_enabled());
		fifo_probe = 1;
		assert(stock_probe_enabled());
		fifo_cycle = 0;
		assert(!stock_probe_enabled());
		fifo_cycle = 1;
		fifo_sensing = 1;
		assert(!stock_probe_enabled());
		fifo_sensing = 2;
		fifo_power_order = 0;
		assert(!stock_probe_enabled());
		fifo_power_order = 1;
		fifo_rearm = 2;
		assert(!stock_probe_enabled());
		return 0;
	}
	if (!strcmp(which, "cycle_duration")) {
		assert(cycle_hold_ms(0) == 300 && cycle_hold_ms(299) == 300 && cycle_hold_ms(300) == 300);
		assert(cycle_hold_ms(301) == 301 && cycle_hold_ms(20000) == 20000 && cycle_hold_ms(30000) == 30000);
		assert(cycle_hold_ms(30001) == 300 && cycle_hold_ms(UINT32_MAX) == 300);
		return 0;
	}
	tlmm_model_at(0x03d00000);
	model.cfg[SDA] = 3;
	model.cfg[SCL] = 0x40;
	model.io[SDA] = model.io[SCL] = 2;
	model.after_write = changed;
	device.written = capture_address;
	device.reg[0xfe] = strcmp(which, "mismatch") ? 0x36 : 0xa1;
	device.reg[0xff] = 0x39;
	if (!strcmp(which, "rail")) { enable_level = 0; }
	if (!strcmp(which, "reset")) { reset_level = 0; }
	if (!strcmp(which, "busy")) { device.stuck = true; }
	if (!strcmp(which, "alternate")) { model.cfg[SDA] |= 1u << 2; }
	if (!strcmp(which, "egpio")) { model.cfg[SCL] |= 1u << 11; }
	if (!strcmp(which, "unmap")) { fail_map = 3; }
	if (!strcmp(which, "board")) { phone.name = "other"; }
	if (!strcmp(which, "nack")) { device.absent = true; }
	if (!strcmp(which, "stretch")) { device.stretch = 3; }
	if (!strcmp(which, "timeout")) { device.stretch = 1000; }
	const uint32_t sda_cfg = model.cfg[SDA], scl_cfg = model.cfg[SCL];
	changed();
	if (!strcmp(which, "linux_r1_owners")) {
		fifo_probe = 2;
		power.which = which;
		for (unsigned i = 0; i < 4; i++) {
			uint32_t owner = (i & 1) ? (1u << 11) : CFG_FUNCTION(1);
			power.reset_cfg = i < 2 ? owner : PULL_DOWN;
			model.cfg[122] = i < 2 ? PULL_DOWN : owner;
			assert(!start_native() && maps == unmaps && !pins_saved);
			assert(!model.writes && !power.requests && !power.reads && !device.starts);
		}
		return 0;
	}
	if (!strcmp(which, "scl_wave")) {
		test_scl_wave();
		return 0;
	}
	if (!strncmp(which, "scl_", 4)) {
		test_scl_slots(which);
		return 0;
	}
	if (!strncmp(which, "raw_", 4)) {
		test_raw_slots(which);
		return 0;
	}
	if (!strncmp(which, "ss_", 3)) {
		test_self_frame(which);
		return 0;
	}
	if (!strncmp(which, "cycle_", 6) || !strncmp(which, "linux_", 6) ||
	    !strncmp(which, "sensing_", 8) || !strncmp(which, "miui_", 5) ||
	    !strncmp(which, "params_", 7) || !strncmp(which, "order_", 6) || !strncmp(which, "probe_", 6)) {
		test_cycle(which);
		return 0;
	}
	if (!strncmp(which, "matrix_", 7)) {
		test_matrix(which);
		return 0;
	}
	if (!strncmp(which, "rearm_", 6)) {
		test_rearm(which);
		return 0;
	}
	if (!strcmp(which, "gesture_nack") || !strcmp(which, "gesture_nack_pending") || !strcmp(which, "fifo_partial") || !strcmp(which, "poll_empty")) {
		test_read_errors(which);
		return 0;
	}
	if (!strcmp(which, "reports") || !strcmp(which, "gesture") || !strcmp(which, "gesture_split")) {
		test_reports(which);
		return 0;
	}
	hakios_ftm5_cepheus_probe();
	assert(maps - (fail_map != 0) == unmaps && model.elsewhere == 0 && device.driven_high == 0);
	assert(model.cfg[SDA] == sda_cfg && model.cfg[SCL] == scl_cfg && model.io[SDA] == 2 && model.io[SCL] == 2);
	if (!strcmp(which, "identity") || !strcmp(which, "stretch") || !strcmp(which, "mismatch")) {
		const uint8_t address[] = { 0x20, 0, 0, 0 };
		assert(address_count == sizeof(address) && !memcmp(address_bytes, address, sizeof(address)));
		assert(device.starts == 2 && device.stops == 1 && device.bytes_in == 5 && device.bytes_out == 2);
		assert(logged(!strcmp(which, "mismatch") ? "a1:39 (unrecognized)" : "36:39 (FTM5)"));
	} else if (!strcmp(which, "nack") || !strcmp(which, "timeout")) {
		assert(device.starts == 1 && address_count == 0);
		assert(logged(!strcmp(which, "nack") ? "NACK" : "SCL timeout"));
	} else {
		assert(model.writes == 0 && device.starts == 0);
		if (!strcmp(which, "board")) { assert(maps == 0); }
	}
	return 0;
}
