/* Host model for the same inline board driver. No system or device calls. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DARWIN_MMIO_TEST
static uint32_t rd(uintptr_t);
static void wr(uintptr_t, uint32_t);
static void spin_us(uint32_t);
#include "venus-cc.h"

#define G ((uintptr_t)0x100000u)
#define V ((uintptr_t)0xab00000u)
#define OFF 0x80000000u
#define AH (G + 0xb004)
#define GX (G + 0xb040)
#define VX (V + 0x984)
#define MODE (V + 0x42c)
#define OP (V + 0x464)
#define USR (V + 0x438)
#define STAT (V + 0x45c)
#define CMD (V + 0x7f0)
#define CFG (V + 0x7f4)
#define PCAL 0x04000000u
#define ARRAY_N(x) (sizeof(x) / sizeof((x)[0]))
static const uintptr_t gates[] = {
	G + 0xb02c, G + 0xb024, G + 0xb028, V + 0x850, V + 0x890, V + 0x8d0, V + 0x8f4, VX, GX, AH
};
static const uintptr_t domains[] = { V + 0x814, V + 0x874, V + 0x8b4 };
static struct {
	uint32_t gcc[0xb044 / 4], video[0x1000 / 4];
} bank, initial;
static struct venus_cc cc;
static unsigned reads, writes, elapsed, drop, automatic, lock_fail, late_unlock;
static uint32_t ignored[10], dropped_hint;
static uintptr_t hang_on, hang_off;
static bool no_cal, stuck_cmd, stuck_root, boot, drift, ahb_hidden;
static unsigned ahb_writes;
static unsigned asserts, releases, pulse, starts, active_cfg;
static unsigned sequence[64], seq;
static uint32_t *reg(uintptr_t a)
{
	assert(!(a & 3));
	if (a >= V && a < V + sizeof(bank.video)) return &bank.video[(a - V) / 4];
	assert(a >= G && a < G + sizeof(bank.gcc));
	return &bank.gcc[(a - G) / 4];
}

static void spin_us(uint32_t n)
{
	elapsed += n;
	if (drift && n == 1) {
		/* A client arrives between the two map1 reads. */
		*reg(gates[6]) = 1;
		drift = false;
	}
	assert(elapsed < 10000);
}

static uint32_t rd(uintptr_t a)
{
	if (a >= V) {
		assert((*reg(AH) & 1) && (*reg(GX) & (OFF | 1)) == 1);
		assert(!(*reg(AH) & OFF) || (*reg(AH) & 2));
	}
	assert(++reads < 20000);
	return *reg(a);
}

static void update_root(void)
{
	bool running = *reg(CMD) & 2;
	for (unsigned i = 3; i < 7; i++) running |= (*reg(gates[i]) & OFF) == 0;
	if (running && !stuck_root) *reg(CMD) &= ~OFF;
	else *reg(CMD) |= OFF;
}

static void wr(uintptr_t a, uint32_t b)
{
	const uint32_t old = rd(a);
	assert(++writes < 256);
	if (writes == drop) {
		for (unsigned i = 0; i < ARRAY_N(gates); i++) {
			if (a == gates[i] && ((old ^ b) & b & 0x6000)) {
				ignored[i] = (old ^ b) & 0x6000;
				dropped_hint = 1u << (2*i + (ignored[i] == 0x4000));
			}
		}
		return;
	}
	if (a == gates[6] && ahb_hidden) {
		assert(!old && b == (ahb_writes ? 0u : 1u));
		ahb_writes++;
		return;
	}
	if (a == CMD) {
		*reg(CMD) = b;
		update_root();
		if (b & 1) {
			assert(((b & 2) || (boot && active_cfg == 0x100000)) && !(b & OFF));
			if (!stuck_cmd) {
				active_cfg = *reg(CFG) & 0x10371f;
				if (active_cfg == 0x103) assert((*reg(MODE) & (OFF | 1)) == (OFF | 1));
				*reg(CMD) &= ~0x11u;
			}
		}
		return;
	}
	if (a == CFG) {
		assert((*reg(CMD) & 3) == 2 || (boot && active_cfg == 0x100000 && b == 0));
		*reg(CMD) |= 0x10;
		*reg(a) = b;
		return;
	}
	if (a == OP) {
		assert(b <= 1);
		if (b) {
			starts++;
			assert((*reg(MODE) & 0x800004) == 0x800004);
			assert(*reg(V + 0x430) == (cc.stream ? 0x19u : 0x14u));
			assert(*reg(V + 0x434) == 0x44);
			assert(*reg(V + 0x46c) == (cc.stream ? 0u : 0xd555u));
			assert(*reg(V + 0x444) == 0x20485699 && *reg(V + 0x448) == 0x2267);
			assert(*reg(V + 0x44c) == 0x24 && *reg(V + 0x43c) == 0x805 && *reg(V + 0x440) == 0xd0);
			if (hang_on != MODE && starts != lock_fail) *reg(MODE) |= OFF;
			if (!no_cal) *reg(STAT) |= PCAL;
		} else {
			assert(!(*reg(MODE) & 1) && !(*reg(USR) & 7));
			if (hang_off != MODE) *reg(MODE) &= ~OFF;
		}
		*reg(a) = b;
		return;
	}
	if (a == MODE) {
		if (b & 1) assert((*reg(USR) & 7) == 7 && (b & OFF));
		else assert(active_cfg <= 1 || (boot && active_cfg == 0x100000));
		if (!(b & 4)) *reg(STAT) &= ~PCAL;
		if ((b & 1) && starts == late_unlock) b &= ~OFF;
		*reg(a) = b;
		return;
	}
	for (unsigned i = 0; i < ARRAY_N(domains); i++) {
		if (a != domains[i]) continue;
		assert((old ^ b) == 1);
		if (b & 1) {
			if (i < 2) assert(*reg(domains[i + 1]) & 1);
			for (unsigned j = 0; j < 7; j++) assert((*reg(gates[j]) & 5) == 0);
			if (hang_off != a) b &= ~OFF;
		} else {
			if (i) assert(*reg(domains[i - 1]) & OFF);
			if (hang_on != a) b |= OFF;
		}
		*reg(a) = b;
		if (automatic & (1u << (i + 3))) {
			if (b & OFF) *reg(gates[i + 3]) &= ~OFF;
			else *reg(gates[i + 3]) |= OFF;
			update_root();
		}
		return;
	}
	for (unsigned i = 0; i < ARRAY_N(gates); i++) {
		if (a != gates[i]) continue;
		assert(!((old ^ b) & ~0x6005u));
		b = (b & ~ignored[i]) | (old & ignored[i]);
		if (a == AH && ignored[i] && !drop) b &= ~OFF; /* HWCG un-gates AHB */
		if ((old ^ b) & 4) {
			assert((b & (OFF | 1)) == OFF);
			for (unsigned j = 0; j < 3; j++) assert(*reg(domains[j]) & OFF);
			if (b & 4) {
				asserts++;
				pulse = elapsed;
			} else {
				assert(elapsed - pulse >= 150 && elapsed - pulse <= 250);
				releases++;
			}
			sequence[seq++] = i + ((b & 4) ? 10 : 20);
		}
		if ((old ^ b) & 1) {
			sequence[seq++] = i + ((b & 1) ? 30 : 40);
			if (b & 1) {
				if (i < 7) assert(asserts == 4 && releases == 4);
				if (i < 6) assert(((b | ignored[i]) & 0x6000) == 0x6000);
				if (i >= 3 && i < 7) assert(active_cfg == 0x103);
				if (a != hang_on) b &= ~OFF;
			} else if (a != hang_off && !(boot && i == 6) && !(automatic & (1u << i))) b |= OFF;
		}
		*reg(a) = b;
		update_root();
		return;
	}
	/* Every other write must target the Trion data registers. */
	assert(a == USR || a == V + 0x430 || a == V + 0x434 || a == V + 0x46c ||
	    a == V + 0x444 || a == V + 0x448 || a == V + 0x44c || a == V + 0x43c || a == V + 0x440);
	*reg(a) = b;
}

static void init(void)
{
	memset(&bank, 0, sizeof(bank));
	memset(&cc, 0, sizeof(cc));
	memset(ignored, 0, sizeof(ignored));
	dropped_hint = automatic = lock_fail = late_unlock = 0;
	reads = writes = elapsed = drop = starts = seq = asserts = releases = pulse = 0;
	hang_on = hang_off = 0;
	no_cal = stuck_root = stuck_cmd = boot = drift = ahb_hidden = false;
	ahb_writes = 0;
	for (unsigned i = 0; i < ARRAY_N(gates); i++) *reg(gates[i]) = OFF | 0x100;
	for (unsigned i = 0; i < 3; i++) *reg(domains[i]) = 0x20001;
	*reg(CMD) = OFF;
	*reg(CFG) = 0x8001;
	*reg(USR) = 0x3100;
	*reg(V + 0x430) = 0x20;
	*reg(gates[4]) |= 0x4000;
	active_cfg = 1;
	initial = bank;
}

static void warm(void)
{
	init();
	*reg(GX) = 1;
	*reg(AH) = OFF | 0x6003;
	*reg(VX) = 1;
	*reg(STAT) = PCAL;
	*reg(MODE) = 4;
	initial = bank;
}

/* mi9-camera-venus-map1-20261227/camera-045s/kernel.log */
static void map1(void)
{
	init();
	boot = true;
	*reg(AH) = OFF | 3;
	*reg(GX) = OFF;
	*reg(VX) = 1;
	for (unsigned i = 0; i < 3; i++) *reg(domains[i]) = 0x226001;
	*reg(CMD) = 0;
	active_cfg = *reg(CFG) = 0x100000;
	*reg(USR) = 1;
	*reg(gates[0]) = OFF;
	*reg(gates[1]) = *reg(gates[2]) = OFF | 0x4220;
	for (unsigned i = 3; i < 6; i++) *reg(gates[i]) = OFF | 0x220;
	*reg(gates[6]) = 0;
	initial = bank;
}

static void restored(void)
{
	assert(!cc.held && !cc.gates && !cc.resets && !cc.domains && !cc.words && !cc.rcg && !cc.pll);
	assert(!memcmp(&bank, &initial, sizeof(bank)));
	assert(active_cfg == (boot ? 0x100000u : 1u));
}

static bool start(void)
{
	return venus_cc_on(&cc, G, V, 192, true);
}

static bool stream_start(void)
{
	if (!venus_cc_access(&cc, G, V, 256, true)) return false;
	assert(!cc.stream && cc.step == VCC_ACCESS);
	cc.stream = true;
	return venus_cc_enable(&cc, 256, true);
}

static void stream_test(void)
{
	/* A nonzero alpha on handoff must be cleared, then restored exactly. */
	map1();
	*reg(V + 0x46c) = 0xd555;
	initial = bank;
	assert(stream_start() && cc.stream && starts == 2 && cc.cal_lock && cc.run_lock);
	assert(active_cfg == 0x103 && *reg(CFG) == 0x103);
	assert(*reg(V + 0x430) == 25 && *reg(V + 0x46c) == 0);
	assert(19200000u * *reg(V + 0x430) / 2 == 240000000u);
	unsigned enabled = writes;
	assert(venus_cc_off(&cc));
	restored();
	unsigned total = writes;
	/* A subsequent default acquisition must run the original PIL profile. */
	asserts = releases = starts = seq = writes = 0;
	assert(start() && !cc.stream && *reg(V + 0x430) == 20 && *reg(V + 0x46c) == 0xd555);
	assert(venus_cc_off(&cc));
	restored();
	for (unsigned i = 1; i <= total; i++) {
		map1();
		*reg(V + 0x46c) = 0xd555;
		initial = bank;
		drop = i;
		bool on = stream_start();
		if (i <= enabled) assert(on == (dropped_hint != 0) && cc.retention_ignored == dropped_hint);
		else assert(on && !venus_cc_off(&cc) && cc.held);
		assert(venus_cc_off(&cc));
		restored();
	}
	for (unsigned i = 0; i <= 2; i++) {
		map1();
		automatic = 0x30;
		ahb_hidden = no_cal = true;
		lock_fail = i;
		assert(stream_start() == !i);
		if (i) assert(!cc.held && cc.fault_reg == 0x42c);
		else assert(cc.ahb_unconfirmed && cc.auto_gates == 0x70 && active_cfg == 0x103);
		assert(venus_cc_off(&cc));
		restored();
	}
	/* The stream option must not bypass the calibration voltage floor. */
	map1();
	assert(venus_cc_access(&cc, G, V, 128, true));
	cc.stream = true;
	assert(!venus_cc_enable(&cc, 128, true) && !starts);
	restored();
}

int main(void)
{
	struct venus_cc_snapshot p;
	stream_test();
	init();
	assert(!venus_cc_read(&p, G, V, 192, false));
	assert(!venus_cc_on(&cc, G, V, 0, true));
	assert(!venus_cc_on(&cc, G, V, 64, false));
	assert(!venus_cc_on(&cc, G, 0, 192, true));
	assert(!venus_cc_on(&cc, G, G, 192, true));
	assert(!venus_cc_on(&cc, G, UINTPTR_MAX - 3, 192, true));
	assert(!reads && !writes);
	assert(!venus_cc_read(&p, G, V, 192, true) && reads == 2 && !writes);
	assert(venus_cc_access(&cc, G, V, 64, true));
	assert(writes == 2 && !starts && cc.held && !cc.before.calibrated && !cc.before.ready);
	assert(!venus_cc_access(&cc, G, V, 64, true) && cc.held);
	assert(!start() && cc.held && writes == 2);
	assert(venus_cc_off(&cc) && writes == 4);
	restored();
	init();
	assert(!venus_cc_on(&cc, G, V, 128, true));
	assert(!starts && !cc.before.calibrated && !cc.before.ready);
	restored();
	init();
	assert(start() && cc.held && starts == 2);
	unsigned enabled = writes;
	assert(!start() && writes == enabled);
	assert(venus_cc_off(&cc));
	restored();
	unsigned all = writes;
	assert(venus_cc_off(&cc) && writes == all);
	static const unsigned order[] = {39,38,37, 10,13,11,12, 20,23,21,22,
	    30,31,32,33,34,35,36, 46,45,44,43,42,41,40,47,48,49};
	assert(seq == ARRAY_N(order) && !memcmp(sequence, order, sizeof(order)));
	warm();
	assert(venus_cc_read(&p, G, V, 64, true) && p.ready && p.idle && p.calibrated && !writes);
	assert(venus_cc_on(&cc, G, V, 64, true) && starts == 1);
	assert(!cc.cal_lock && (cc.run_lock & OFF));
	assert(venus_cc_off(&cc));
	restored();

	/* Never reset or take over an already active client. */
	for (unsigned i = 0; i < 7; i++) {
		warm();
		*reg(gates[i]) = 1;
		assert(!start() && !writes && !cc.held);
	}
	for (unsigned i = 0; i < 3; i++) {
		warm();
		*reg(domains[i]) = OFF;
		assert(!start() && !writes);
		*reg(domains[i]) = 3;
		assert(!start() && !writes);
	}
	warm();
	*reg(MODE) |= 1u << 20;
	assert(!start() && !writes);
	warm();
	*reg(CFG) = 0x103;
	assert(!start() && !writes);
	warm();
	*reg(AH) = 1;
	assert(!start() && !writes && !cc.before.ready);
	warm();
	*reg(STAT) = ~0u;
	assert(!start() && !writes);

	for (unsigned i = 0; i < ARRAY_N(gates); i++) {
		init();
		hang_on = gates[i];
		assert(!start());
		restored();
		init();
		assert(start());
		hang_off = gates[i];
		assert(!venus_cc_off(&cc) && cc.held);
		hang_off = 0;
		*reg(gates[i]) |= OFF;
		update_root();
		assert(venus_cc_off(&cc));
		restored();
	}
	for (unsigned i = 0; i < 3; i++) {
		init();
		hang_on = domains[i];
		assert(!start());
		restored();
		init();
		assert(start());
		hang_off = domains[i];
		assert(!venus_cc_off(&cc) && cc.held);
		*reg(domains[i]) &= ~OFF;
		assert(venus_cc_off(&cc));
		restored();
	}
	init();
	hang_on = MODE;
	assert(!start());
	restored();
	warm();
	assert(start());
	hang_off = MODE;
	assert(!venus_cc_off(&cc) && cc.held && cc.pll && !cc.rcg);
	assert(cc.domains == 3 && cc.fault_reg == 0x42c);
	*reg(MODE) &= ~OFF;
	assert(venus_cc_off(&cc));
	restored();
	/* power6: STATUS stays zero while MODE.LOCK asserts. Each RUN
	 * needs its own confirmed LOCK, regardless of PCAL_DONE. */
	for (unsigned i = 0; i <= 2; i++) {
		map1();
		automatic = 0x30;
		no_cal = true;
		lock_fail = i;
		assert(start() == (i == 0));
		assert(starts == (i == 1 ? 1u : 2u));
		assert(cc.cal_lock == (i == 1 ? 0u : 0x80800005u));
		assert(cc.run_lock == (i ? 0u : 0x80800005u));
		assert(!*reg(STAT));
		if (i) assert(!cc.held && cc.fault_reg == 0x42c);
		assert(venus_cc_off(&cc));
		restored();
	}
	for (unsigned i = 1; i <= 2; i++) {
		map1();
		late_unlock = i;
		assert(!start() && starts == i && cc.fault_reg == 0x42c);
		assert((cc.cal_lock != 0) == (i == 2) && !cc.run_lock);
		restored();
	}
	init();
	stuck_cmd = true;
	assert(!start() && cc.held && cc.pll && cc.rcg);
	stuck_cmd = false;
	*reg(CMD) &= ~1u;
	assert(venus_cc_off(&cc));
	restored();
	init();
	assert(start());
	stuck_cmd = true;
	assert(!venus_cc_off(&cc) && cc.held && cc.pll && cc.rcg);
	assert((*reg(MODE) & (OFF | 1)) == (OFF | 1));
	stuck_cmd = false;
	*reg(CMD) &= ~1u;
	assert(venus_cc_off(&cc));
	restored();
	init();
	stuck_root = true;
	assert(!start() && cc.held && cc.pll);
	stuck_root = false;
	assert(venus_cc_off(&cc));
	restored();

	/* Lose each individual write on a cold path, including every
	 * shutdown write. A pending stage must be retryable. */
	for (unsigned i = 1; i <= all; i++) {
		init();
		drop = i;
		bool on = start();
		if (i <= enabled) assert(on == (dropped_hint != 0) && cc.retention_ignored == dropped_hint);
		else assert(on && !venus_cc_off(&cc) && cc.held);
		assert(venus_cc_off(&cc));
		restored();
	}
	map1();
	assert(venus_cc_on(&cc, G, V, 256, true));
	assert(cc.before.boot && cc.before.idle && cc.before.ready && *reg(USR) == 7);
	assert((*reg(AH) & 0x6003) == 0x6003 && *reg(CFG) == 0x103);
	unsigned map_on = writes;
	assert(venus_cc_off(&cc));
	restored();
	unsigned map_total = writes;
	for (unsigned i = 1; i <= map_total; i++) {
		map1();
		drop = i;
		bool on = start();
		if (i <= map_on) assert(on == (dropped_hint != 0) && cc.retention_ignored == dropped_hint);
		else assert(on && !venus_cc_off(&cc) && cc.held);
		assert(venus_cc_off(&cc));
		restored();
	}
	/* power4: AHB retention bit 13 reads zero. Also model an
	 * implementation without any of the optional retention flags. */
	for (unsigned n = 0; n < 2; n++) {
		map1();
		ignored[9] = n ? 0x6000 : 0x2000;
		if (n) for (unsigned i = 0; i < 6; i++) ignored[i] = 0x6000;
		assert(start() && cc.step == VCC_ON && !cc.fault_reg);
		assert(cc.retention_ignored == (n ? 0xc0fd7u : 0x40000u));
		assert((*reg(AH) & 7) == 3 && venus_cc_off(&cc));
		*reg(AH) |= OFF;
		restored();
	}
	/* power5: MVS0 reports 0x220, and MVS1 uses the same voted
	 * branch operations. Only GDSC collapse stops a hardware vote. */
	for (unsigned i = 1; i < 4; i++) {
		map1();
		automatic = i << 4;
		assert(start() && cc.step == VCC_ON && cc.auto_gates == (automatic | 0x40));
		for (unsigned j = 4; j <= 5; j++) {
			assert(*reg(gates[j]) & 1);
			assert(cc.old_gate[j] == ((automatic & (1u << j)) ? 0x220 : 0x80000220u));
		}
		assert(venus_cc_off(&cc));
		restored();
	}
	map1();
	automatic = 0x30;
	struct venus_cc_snapshot boot_state = {0};
	*reg(GX) = 1;
	assert(venus_cc_read(&boot_state, G, V, 256, true) && boot_state.boot);
	cc.before = cc.checked = boot_state;
	cc.domains = 3;
	assert(vcc_idle_gate(&cc, 4, 0x220) && vcc_idle_gate(&cc, 5, 0x220));
	assert(!vcc_idle_gate(&cc, 4, 0x221) && !vcc_idle_gate(&cc, 4, 0x224));
	assert(!vcc_idle_gate(&cc, 4, 0x200) && !vcc_idle_gate(&cc, 3, 0x220));
	cc.domains = 2;
	assert(!vcc_idle_gate(&cc, 4, 0x220));
	/* power7: enable and withdraw a non-reflected IRIS_AHB vote.
	 * Outside this handoff the missing enable still fails. */
	map1();
	automatic = 0x30;
	ahb_hidden = no_cal = true;
	assert(start() && cc.step == VCC_ON && cc.auto_gates == 0x70);
	assert(cc.ahb_unconfirmed && ahb_writes == 1 && !*reg(gates[6]));
	assert(venus_cc_off(&cc) && ahb_writes == 2);
	restored();
	map1();
	ahb_hidden = true;
	assert(!start() && !cc.held && cc.fault_reg == 0x8f4 && !cc.ahb_unconfirmed);
	restored();
	/* Keep GCC XO across the SMMU and MM2/MM3 stages. */
	map1();
	assert(!venus_cc_enable(&cc, 256, true) && !reads && !writes);
	assert(venus_cc_access(&cc, G, V, 256, true) && cc.step == VCC_ACCESS);
	assert(!venus_cc_enable(&cc, 256, false) && cc.held && writes == 1);
	*reg(AH) &= ~OFF; /* HWCG un-gates AHB */
	assert(venus_cc_enable(&cc, 256, true) && cc.step == VCC_ON);
	assert(cc.checked.gcc_ahb == 3 && cc.before.gcc_ahb == (OFF | 3));
	assert(!venus_cc_enable(&cc, 256, true) && cc.held);
	assert(writes == map_on && *reg(GX) == 1);
	*reg(AH) |= OFF;
	assert(venus_cc_off(&cc) && writes == map_total);
	restored();
	map1();
	assert(venus_cc_access(&cc, G, V, 256, true));
	*reg(gates[0]) = 0;
	assert(!venus_cc_enable(&cc, 256, true) && !cc.held && writes == 2);
	assert(cc.step == VCC_RECHECK && cc.fault_reg == 0xb02c && !cc.fault_value);
	map1();
	drift = true;
	assert(!start() && !cc.held && cc.before.boot && writes == 2 && !starts);
	assert(*reg(gates[6]) == 1 && *reg(AH) == (OFF | 3));
	assert(cc.step == VCC_RECHECK && cc.fault_reg == 0x8f4 && cc.fault_value == 1);
	map1();
	assert(!venus_cc_on(&cc, G, V, 128, true) && writes == 2);
	restored();
	static const uintptr_t mismatch[] = { MODE, OP, USR, CMD, CFG, V + 0x8f4, V + 0x814, V + 0x850 };
	for (unsigned i = 0; i < ARRAY_N(mismatch); i++) {
		map1();
		*reg(mismatch[i]) ^= 1;
		assert(!start() && !cc.held && !cc.before.idle && writes == 2 && !starts);
	}
	printf("Venus VideoCC 200/240 MHz, cold/warm/map1, ownership, timeouts and %u+%u dropped writes passed\n",
	    all, map_total);
}
