/*
 * Mi 9 SM8150 v2 VideoCC, VPU 5 and PIL at 200 MHz or VIDC at 240 MHz.
 * Include in camera.c after mmio.h and time.h. Source references and
 * the ownership contract are in venus-cc.md. No RPMh or PAS calls here.
 */
#ifndef CEPHEUS_VENUS_CC_H
#define CEPHEUS_VENUS_CC_H

enum {
	VCC_AHB = 0xb004, VCC_GXO = 0xb040, VCC_XO = 0x984,
	VCC_MODE = 0x42c, VCC_L = VCC_MODE + 4, VCC_USER = VCC_MODE + 0xc,
	VCC_ALPHA = VCC_MODE + 0x40,
	VCC_STATUS = VCC_MODE + 0x30, VCC_OP = VCC_MODE + 0x38,
	VCC_CMD = 0x7f0, VCC_CFG = 0x7f4,
	VCC_ROOT = 2, VCC_UPDATE = 1, VCC_HW_CLK = 1u << 20, VCC_CFG_MASK = 0x10371f,
	VCC_RESET_N = 4, VCC_BYPASS = 1u << 23, VCC_PCAL = 1u << 26,
	VCC_PERIPH = 1u << 13, VCC_MEM = 1u << 14, VCC_RESET = 4,
	VCC_RETAIN = VCC_PERIPH | VCC_MEM,
};
#define VCC_HIGH (1u << 31) /* CBCR OFF, CMD ROOT_OFF, PLL LOCK or GDSCR PWR_ON */

static const uint16_t vcc_domains[] = { 0x814, 0x874, 0x8b4 };
static const uint16_t vcc_gates[] = {
	0xb02c, 0xb024, 0xb028, 0x850, 0x890, 0x8d0, 0x8f4,
	VCC_XO, VCC_GXO, VCC_AHB
};
static const uint8_t vcc_bridge[] = { 0, 3, 1, 2 };
/* No TEST_CTL writes on v2. Default to the PIL profile, PLL main ~400 MHz.
 * Both profiles use IRIS = PLL0 MAIN / 2 (videocc-sm8150.c:164-170).
 * sm8150-v2.dtsi:367-369 starts VIDC at 240 MHz. PIL sets its DT rate
 * only when unset (subsys-pil-tz.c:272-275). venus_hfi.c:4750,4939-4950
 * selects the VIDC rate before invoking PIL. */
static const struct { uint16_t reg; uint32_t value; } vcc_config[] = {
	{ 0x04, 0x14 }, { 0x08, 0x44 }, { 0x40, 0xd555 },
	{ 0x18, 0x20485699 }, { 0x1c, 0x2267 }, { 0x20, 0x24 },
	{ 0x10, 0x805 }, { 0x14, 0xd0 }
};
enum {
	VCC_WORDS = sizeof(vcc_config) / sizeof(*vcc_config),
	VCC_MVSC = 3, VCC_MVS0, VCC_MVS1, VCC_IRIS_AHB, VCC_VIDEO_XO,
	VCC_GCC_XO, VCC_GCC_AHB, VCC_GATES
};
_Static_assert(VCC_GATES == sizeof(vcc_gates) / sizeof(*vcc_gates), "wrong gate count");

struct venus_cc_snapshot {
	uint32_t gcc_ahb, gcc_xo, xo, gdsc[3], branch[7];
	uint32_t mode, status, opmode, cmd, cfg, user;
	bool idle, calibrated, ready, boot;
};

/* Last stage entered. Keep it through rollback for the caller's log. */
enum venus_cc_step {
	VCC_ENTRY, VCC_GCC, VCC_ACCESS, VCC_RECHECK, VCC_POWER,
	VCC_BRIDGE, VCC_AXI, VCC_SOURCE, VCC_TRION, VCC_IRIS, VCC_CORE, VCC_ON
};

/* Zero-initialize once. Never drop the parent votes or mappings while
 * held, including after an unsuccessful rollback. Retry off in that case. */
struct venus_cc {
	uintptr_t gbase, vbase;
	struct venus_cc_snapshot before, checked;
	unsigned step;
	uint32_t old_pll[VCC_WORDS], old_gate[VCC_GATES];
	uint32_t collapsed[3]; /* last verified OFF reads after streaming */
	unsigned gates, domains, resets, words, auto_gates;
	unsigned retention_ignored; /* bits 2*i, 2*i+1: PERIPH, MEM did not latch */
	bool held, pll, rcg, retention, ahb_unconfirmed;
	/* Set only between successful access and enable. No live retuning. */
	bool stream;
	uint32_t cal_lock, run_lock; /* MODE readbacks, zero if no confirmed lock */
	uint32_t fault_reg, fault_value;
};

static inline bool
vcc_valid(uintptr_t g, uintptr_t v, unsigned mmcx, bool buses)
{
	return buses && mmcx >= 64 && mmcx <= 384 && g && v && !((g | v) & 3) &&
	    g <= UINTPTR_MAX - 0xb044 && v <= UINTPTR_MAX - 0x1000 &&
	    (g + 0xb044 <= v || v + 0x1000 <= g);
}

static inline bool
vcc_gcc_ok(uint32_t ahb, uint32_t xo)
{
	/* AHB has HWCG. With HWCG set it may report OFF between requests. */
	return (ahb & 1) && !(ahb & VCC_RESET) && (!(ahb & VCC_HIGH) || (ahb & 2)) &&
	    (xo & (VCC_HIGH | VCC_RESET | 1)) == 1;
}

static inline bool
vcc_stopped(uint32_t cbcr)
{
	return (cbcr & (VCC_HIGH | 7)) == VCC_HIGH;
}

/* Exact Mi 9 map1 handoff after enabling GCC XO. No enabled engines,
 * Trion in reset (USER_CTL MAIN is only a selection, OUTCTRL is clear).
 * IRIS_AHB is a VOTED gate with no local vote. Its OFF indication can
 * stay clear while the CXO root is hardware controlled. Ignore only
 * OFF on HWCG AHB, voted IRIS_AHB and the HW-controlled CXO root.
 * The six working branches must still all report OFF. */
static inline bool
vcc_boot_state(const struct venus_cc_snapshot *p)
{
	static const uint32_t cbcr[] = {
		0x80000000, 0x80004220, 0x80004220, 0x80000220, 0x80000220, 0x80000220, 0
	};
	if ((p->gcc_ahb & ~VCC_HIGH) != 3 || p->gcc_xo != 1 || p->xo != 1 ||
	    (p->cmd & ~VCC_HIGH) || p->cfg != VCC_HW_CLK || p->mode || p->opmode || p->status ||
	    p->user != 1) return false;
	for (unsigned i = 0; i < 3; i++)
		if (p->gdsc[i] != 0x226001) return false;
	for (unsigned i = 0; i < VCC_IRIS_AHB; i++)
		if (p->branch[i] != cbcr[i]) return false;
	return !(p->branch[VCC_IRIS_AHB] & ~VCC_HIGH);
}

/* Pure observation. No VideoCC load until the rail, configuration path
 * and both GCC clocks have been checked. A complete snapshot can be busy. */
static inline bool
venus_cc_read(struct venus_cc_snapshot *p, uintptr_t g, uintptr_t v, unsigned mmcx, bool buses)
{
	if (!p) return false;
	*p = (struct venus_cc_snapshot){0};
	if (!vcc_valid(g, v, mmcx, buses)) return false;
	p->gcc_ahb = rd(g + VCC_AHB);
	p->gcc_xo = rd(g + VCC_GXO);
	if (!vcc_gcc_ok(p->gcc_ahb, p->gcc_xo)) return false;
	p->xo = rd(v + VCC_XO);
	p->mode = rd(v + VCC_MODE);
	p->user = rd(v + VCC_USER);
	p->opmode = rd(v + VCC_OP);
	p->status = rd(v + VCC_STATUS);
	p->cmd = rd(v + VCC_CMD);
	p->cfg = rd(v + VCC_CFG);
	if (p->status == ~0u || p->mode == ~0u || p->user == ~0u || p->opmode == ~0u ||
	    p->cmd == ~0u || p->cfg == ~0u || p->xo == ~0u) return false;
	/* Accept only standby or reset, CXO /1 or bypass, no FORCE or
	 * pending command, no output, FSM, offline request or update. */
	p->idle = !p->opmode && !(p->mode & 0xf0700081u) && !(p->user & 7) &&
	    (p->cmd & (VCC_HIGH | 0xf3)) == VCC_HIGH && (p->cfg & VCC_CFG_MASK) <= 1 &&
	    (vcc_stopped(p->xo) || (p->xo & (VCC_HIGH | 7)) == 1);
	for (unsigned i = 0; i < 3; i++) {
		uint32_t d = p->gdsc[i] = rd(v + vcc_domains[i]);
		if (d == ~0u) return false;
		if ((d & (VCC_HIGH | 7)) != 1) p->idle = false;
	}
	for (unsigned i = 0; i < 7; i++) {
		uint32_t b = p->branch[i] = rd((i < 3 ? g : v) + vcc_gates[i]);
		if (b == ~0u) return false;
		if (!vcc_stopped(b)) p->idle = false;
	}
	p->boot = vcc_boot_state(p);
	if (p->boot) p->idle = true;
	p->calibrated = (p->status & VCC_PCAL) && (p->mode & VCC_RESET_N);
	p->ready = p->idle && (p->calibrated || mmcx >= 192) &&
	    (p->boot || (p->gcc_ahb & VCC_RETAIN) == VCC_RETAIN);
	return true;
}

/* A collapsed SM8150 domain may retain 0x7 in the upper status nibble
 * (as seen on TITAN_TOP). Accept it only if this same owner read that
 * exact word after powering down that domain. Keep the cold handoff
 * checks for the PLL, root, branches, PWR_ON and every control bit. */
static inline bool
vcc_read_access(const struct venus_cc *s, struct venus_cc_snapshot *p, unsigned mmcx, bool buses)
{
	if (!venus_cc_read(p, s->gbase, s->vbase, mmcx, buses)) return false;
	if (p->boot || !s->collapsed[0]) return true;
	struct venus_cc_snapshot reset = *p;
	for (unsigned i = 0; i < 3; i++) {
		if (p->gdsc[i] != s->collapsed[i] ||
		    (p->gdsc[i] != 0x70226001 && p->gdsc[i] != 0x226001)) return true;
		reset.gdsc[i] = 0x226001;
	}
	if (vcc_boot_state(&reset)) {
		p->boot = p->idle = true;
		p->ready = mmcx >= 192;
	}
	return true;
}

static inline uintptr_t
vcc_addr(struct venus_cc *s, unsigned reg)
{
	return (reg >= 0xb000 ? s->gbase : s->vbase) + reg;
}

static inline bool
vcc_fault(struct venus_cc *s, unsigned reg, uint32_t value)
{
	s->fault_reg = reg;
	s->fault_value = value;
	return false;
}

static inline bool
vcc_wait(struct venus_cc *s, unsigned reg, uint32_t mask, uint32_t want)
{
	for (unsigned us = 0;; us++) {
		uint32_t val = rd(vcc_addr(s, reg));
		if (val != ~0u && (val & mask) == want) return true;
		if (val == ~0u || us == 500) return vcc_fault(s, reg, val);
		spin_us(1);
	}
}

/* Board mmio.h is included without DARWIN_MMIO_SYNC in camera.c. */
static inline void
vcc_write(uintptr_t a, uint32_t val)
{
	wr(a, val);
#if defined(__aarch64__) && !defined(DARWIN_MMIO_TEST)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
}

static inline bool
vcc_set(struct venus_cc *s, unsigned reg, uint32_t mask, uint32_t bits)
{
	uintptr_t a = vcc_addr(s, reg);
	uint32_t old = rd(a);
	if (old == ~0u) return vcc_fault(s, reg, old);
	uint32_t val = (old & ~mask) | (bits & mask);
	if (val == old) return true;
	vcc_write(a, val);
	uint32_t got = rd(a);
	/* CMD.UPDATE may already have cleared. Check completion separately. */
	if (reg == VCC_CMD) mask &= ~VCC_UPDATE;
	return (got != ~0u && !((val ^ got) & mask)) || vcc_fault(s, reg, got);
}

/* MiCode gdsc-regulator.c:396 and venus_hfi.c:4070 request flags
 * without requiring them to latch. clk-branch.c:143 writes and delays
 * 1 us. On Mi 9 GCC AHB read back 3 after RETAIN_PERIPH. Only tolerate
 * a missing SET of that single hint. Always check ENABLE/HWCG/RESET,
 * the other controls, and the original retention bits on release. */
static inline bool
vcc_retain(struct venus_cc *s, unsigned i, bool request)
{
	unsigned r = vcc_gates[i];
	uintptr_t a = vcc_addr(s, r);
	uint32_t saved = i == VCC_GCC_AHB ? s->before.gcc_ahb : s->old_gate[i];
	for (unsigned j = 0; j < 2; j++) {
		/* GDSC sets memory first. VIDC sets the peripheral first. */
		unsigned mem = i == VCC_GCC_AHB ? 1 - j : j;
		uint32_t bit = mem ? VCC_MEM : VCC_PERIPH;
		uint32_t old = rd(a);
		if (old == ~0u || (old & VCC_RESET) ||
		    (request && ((old ^ saved) & 3))) return vcc_fault(s, r, old);
		uint32_t val = request ? old | bit : (old & ~bit) | (saved & bit);
		if (old != val) vcc_write(a, val);
		spin_us(1);
		uint32_t got = rd(a);
		/* CBCR[31:28] is asynchronous CLK_OFF / NOC_FSM status. */
		if (got == ~0u || ((got ^ val) & (0x0fffffffu & ~bit)))
			return vcc_fault(s, r, got);
		if ((got ^ val) & bit) {
			if (!request || (old & bit)) return vcc_fault(s, r, got);
			s->retention_ignored |= 1u << (2 * i + mem);
		}
	}
	return true;
}

static inline bool
vcc_idle_gate(const struct venus_cc *s, unsigned i, uint32_t value)
{
	if (!s->before.boot || !s->checked.boot || s->domains != 3 ||
	    i < VCC_MVS0 || i > VCC_IRIS_AHB) return vcc_stopped(value);
	/* Voted branches only. After our GDSC transition hardware can
	 * ungate a PSCBC even without a software vote (clk-rcg2.c:703).
	 * power5: MVS0 0x80000220 -> 0x220. No control bit may change. */
	return (value & ~VCC_HIGH) == (s->before.branch[i] & ~VCC_HIGH);
}

/* GCC AHB, GCC XO and VideoCC XO are critical clocks in MiCode. Borrow
 * running clocks as-is. Only a gate enabled here may be disabled here. */
static inline bool
vcc_gate_on(struct venus_cc *s, unsigned i)
{
	unsigned r = vcc_gates[i];
	uint32_t b = rd(vcc_addr(s, r));
	if (i >= VCC_VIDEO_XO && (b & 1)) {
		if (b & VCC_RESET) return vcc_fault(s, r, b);
		return (i == VCC_GCC_AHB && (b & 2)) || vcc_wait(s, r, VCC_HIGH | 1, 1);
	}
	if (!vcc_idle_gate(s, i, b) && !(i == VCC_GCC_AHB && (b & (VCC_HIGH | 7)) == (VCC_HIGH | 2)))
		return vcc_fault(s, r, b);
	s->old_gate[i] = b;
	if (!(b & VCC_HIGH)) s->auto_gates |= 1u << i;
	s->gates |= 1u << i;
	if (i < VCC_IRIS_AHB && !vcc_retain(s, i, true)) return false;
	/* power7: the voted IRIS AHB register reads 0 even after
	 * requesting bit 0. MiCode videocc-sm8150.c:199 uses 0x8f4
	 * and clk-branch.c:60 checks only CLK_OFF on enable. Restrict
	 * that rule to the observed handoff with both MVS gates already
	 * active. The caller must independently verify wrapper HW_VERSION
	 * before starting PAS. A zero read alone does not establish access. */
	if (i == VCC_IRIS_AHB && s->before.boot && s->checked.boot &&
	    !s->before.branch[i] && !s->checked.branch[i] && !b &&
	    s->auto_gates == 0x70 && s->step == VCC_CORE && s->run_lock) {
		s->ahb_unconfirmed = true;
		vcc_write(s->vbase + r, 1);
		if (!vcc_wait(s, r, VCC_HIGH, 0)) return false;
		uint32_t got = rd(s->vbase + r);
		if (got > 1) return vcc_fault(s, r, got);
		s->ahb_unconfirmed = !got;
		return true;
	}
	if (!vcc_set(s, r, 1, 1)) return false;
	if (i >= VCC_GCC_XO) spin_us(10);
	return (i == VCC_GCC_AHB && (b & 2)) || vcc_wait(s, r, VCC_HIGH | 1, 1);
}

static inline bool
vcc_gate_off(struct venus_cc *s, unsigned i)
{
	if (!(s->gates & (1u << i))) return true;
	unsigned r = vcc_gates[i];
	if (i < VCC_IRIS_AHB && !vcc_retain(s, i, false)) return false;
	if (i == VCC_IRIS_AHB && s->ahb_unconfirmed) {
		/* Even a non-reflected vote must be explicitly withdrawn. */
		uint32_t val = rd(s->vbase + r);
		if (val & ~(VCC_HIGH | 1)) return vcc_fault(s, r, val);
		vcc_write(s->vbase + r, val & ~1u);
	} else if (!vcc_set(s, r, 1, 0)) return false;
	if ((i >= VCC_MVS0 && i <= VCC_IRIS_AHB) || i >= VCC_GCC_XO) spin_us(10);
	if (s->auto_gates & (1u << i)) {
		/* The path ran before our vote. Verify withdrawal, then
		 * park IRIS on CXO before collapsing the domains. */
		if (!vcc_wait(s, r, 0x0fffffffu, s->old_gate[i] & 0x0fffffffu)) return false;
	} else if (!vcc_wait(s, r, VCC_HIGH | 1, VCC_HIGH)) return false;
	s->gates &= ~(1u << i);
	return true;
}

static inline bool
vcc_release_reset(struct venus_cc *s)
{
	for (unsigned i = 0; i < 4; i++) {
		if (!(s->resets & (1u << i))) continue;
		if (!vcc_set(s, vcc_gates[vcc_bridge[i]], VCC_RESET, 0)) return false;
		s->resets &= ~(1u << i);
	}
	return true;
}

static inline bool
vcc_reset_bridge(struct venus_cc *s)
{
	for (unsigned i = 0; i < 4; i++) {
		unsigned r = vcc_gates[vcc_bridge[i]];
		uint32_t b = rd(vcc_addr(s, r));
		if (!vcc_stopped(b)) {
			vcc_fault(s, r, b);
			break;
		}
		s->resets |= 1u << i;
		if (!vcc_set(s, r, VCC_RESET, VCC_RESET)) {
			spin_us(200);
			return false;
		}
	}
	spin_us(200);
	return s->resets == 15 && vcc_release_reset(s);
}

static inline bool
vcc_pll_stop(struct venus_cc *s)
{
	return vcc_set(s, VCC_MODE, 1, 0) && vcc_set(s, VCC_USER, 7, 0) &&
	    vcc_set(s, VCC_OP, 1, 0) && vcc_wait(s, VCC_MODE, VCC_HIGH, 0);
}

static inline bool
vcc_pll_run(struct venus_cc *s, uint32_t *locked)
{
	if (!vcc_set(s, VCC_OP, 1, 1) || !vcc_wait(s, VCC_MODE, VCC_HIGH, VCC_HIGH) ||
	    !vcc_set(s, VCC_USER, 7, 7) || !vcc_set(s, VCC_MODE, 1, 1)) return false;
	/* Confirm that lock survived enabling the outputs. Record each
	 * phase separately so a prepare lock cannot stand in for RUN. */
	const uint32_t mask = VCC_HIGH | VCC_BYPASS | VCC_RESET_N | 1;
	uint32_t mode = rd(s->vbase + VCC_MODE);
	if (mode == ~0u || (mode & mask) != mask) return vcc_fault(s, VCC_MODE, mode);
	*locked = mode;
	return true;
}

static inline bool
vcc_pll_start(struct venus_cc *s, unsigned mmcx)
{
	for (unsigned i = 0; i < VCC_WORDS; i++) {
		unsigned r = VCC_MODE + vcc_config[i].reg;
		uint32_t old = s->old_pll[i] = rd(vcc_addr(s, r));
		if (old == ~0u) return vcc_fault(s, r, old);
		s->words = i + 1;
		uint32_t value = vcc_config[i].value;
		/* 19.2 MHz * 25 = 480 MHz. CAL_L and the analog setup stay fixed. */
		if (s->stream && r == VCC_L) value = 25;
		if (s->stream && r == VCC_ALPHA) value = 0;
		if (!vcc_set(s, r, ~0u, value)) return false;
	}
	s->pll = true;
	if (!vcc_set(s, VCC_MODE, VCC_BYPASS, VCC_BYPASS) ||
	    !vcc_set(s, VCC_MODE, VCC_RESET_N, VCC_RESET_N)) return false;
	/* Trion PCAL at 68 * 19.2 MHz needs SVS_L1 even for 200 MHz IRIS. */
	uint32_t status = rd(s->vbase + VCC_STATUS);
	if (status == ~0u) return vcc_fault(s, VCC_STATUS, status);
	if (!(status & VCC_PCAL)) {
		if (mmcx < 192) return vcc_fault(s, VCC_STATUS, status);
		/* clk_trion_pll_prepare (MiCode clk-alpha-pll.c:980):
		 * PCAL_DONE can skip this cycle. It is not a completion
		 * handshake. Wait for LOCK, then STANDBY and loss of LOCK. */
		if (!vcc_pll_run(s, &s->cal_lock) || !vcc_pll_stop(s)) return false;
	}
	if (!vcc_pll_run(s, &s->run_lock)) return false;
	return !s->stream || (vcc_wait(s, VCC_L, ~0u, 25) && vcc_wait(s, VCC_ALPHA, ~0u, 0));
}

static inline bool
vcc_switch(struct venus_cc *s, uint32_t cfg)
{
	/* Only switch between live sources. Never overwrite an unacknowledged
	 * command during rollback. Neither source uses M/N. */
	if (!vcc_wait(s, VCC_CMD, VCC_UPDATE, 0) ||
	    !vcc_set(s, VCC_CMD, VCC_ROOT, VCC_ROOT)) return false;
	if (!vcc_wait(s, VCC_CMD, VCC_HIGH, 0)) {
		vcc_set(s, VCC_CMD, VCC_ROOT, 0);
		return false;
	}
	if (!vcc_set(s, VCC_CFG, VCC_CFG_MASK, cfg) ||
	    !vcc_set(s, VCC_CMD, VCC_UPDATE, VCC_UPDATE) ||
	    !vcc_wait(s, VCC_CMD, VCC_UPDATE | 0x10, 0)) return false;
	return vcc_set(s, VCC_CMD, VCC_ROOT, 0);
}

/* Caller must have stopped PAS and quiesced DMA before releasing a
 * successful acquisition. On a timeout stop at the first uncertain stage. */
static inline bool
venus_cc_off(struct venus_cc *s)
{
	if (!s) return false;
	if (!s->held) return true;
	for (unsigned i = VCC_VIDEO_XO; i > VCC_MVSC; i--)
		if (!vcc_gate_off(s, i - 1)) return false;
	if (s->rcg) {
		if (!vcc_switch(s, s->before.cfg)) return false;
		s->rcg = false;
	}
	if (s->pll) {
		if (!vcc_pll_stop(s) ||
		    !vcc_set(s, VCC_MODE, VCC_RESET_N | VCC_BYPASS, s->before.mode) ||
		    !vcc_set(s, VCC_USER, 7, s->before.user)) return false;
		s->pll = false;
	}
	while (s->words) {
		unsigned i = s->words - 1;
		if (!vcc_set(s, VCC_MODE + vcc_config[i].reg, ~0u, s->old_pll[i])) return false;
		s->words--;
	}
	for (unsigned i = VCC_MVSC; i; i--)
		if (!vcc_gate_off(s, i - 1)) return false;
	if (!vcc_release_reset(s)) return false;
	while (s->domains) {
		unsigned r = vcc_domains[s->domains - 1];
		uint32_t d = rd(s->vbase + r);
		if (d & 6) return vcc_fault(s, r, d);
		spin_us(1);
		if (!vcc_set(s, r, 1, 1)) return false;
		spin_us(1);
		if (!vcc_wait(s, r, VCC_HIGH | 7, 1)) return false;
		if (s->stream && s->step == VCC_ON && s->before.boot)
			s->collapsed[s->domains - 1] = rd(s->vbase + r);
		s->domains--;
	}
	if (s->retention) {
		if (!vcc_retain(s, VCC_GCC_AHB, false)) return false;
		s->retention = false;
	}
	for (unsigned i = VCC_VIDEO_XO; i < VCC_GATES; i++)
		if (!vcc_gate_off(s, i)) return false;
	s->held = false;
	return true;
}

/* Configuration-only stage. No domain, bridge or PLL writes. Use the
 * same lifetime and failure handling as for a full acquisition. */
static inline bool
venus_cc_access(struct venus_cc *s, uintptr_t g, uintptr_t v, unsigned mmcx, bool buses)
{
	if (!s || s->held || !vcc_valid(g, v, mmcx, buses)) return false;
	struct venus_cc fresh = { .gbase = g, .vbase = v, .held = true, .step = VCC_GCC };
	if (s->gbase == g && s->vbase == v)
		for (unsigned i = 0; i < 3; i++) fresh.collapsed[i] = s->collapsed[i];
	*s = fresh;
	if (vcc_gate_on(s, VCC_GCC_AHB) && vcc_gate_on(s, VCC_GCC_XO) &&
	    vcc_read_access(s, &s->before, mmcx, buses)) {
		s->step = VCC_ACCESS;
		return true;
	}
	(void)venus_cc_off(s);
	return false;
}

/* Compare the handoff taken before SMMU attach with the one after the
 * memory votes. Record the first mismatching register, even if it is
 * zero. The only allowed status changes are in vcc_boot_state(). */
static inline bool
vcc_recheck(struct venus_cc *s, unsigned mmcx, bool buses)
{
	const struct venus_cc_snapshot *p = &s->before, *q = &s->checked;
	spin_us(1);
	bool valid = vcc_read_access(s, &s->checked, mmcx, buses);
	if (valid && p->boot && q->boot) return true;
	if (p->gcc_ahb != q->gcc_ahb) return vcc_fault(s, VCC_AHB, q->gcc_ahb);
	if (p->gcc_xo != q->gcc_xo) return vcc_fault(s, VCC_GXO, q->gcc_xo);
	if (p->xo != q->xo) return vcc_fault(s, VCC_XO, q->xo);
	if (p->mode != q->mode) return vcc_fault(s, VCC_MODE, q->mode);
	if (p->opmode != q->opmode) return vcc_fault(s, VCC_OP, q->opmode);
	if (p->user != q->user) return vcc_fault(s, VCC_USER, q->user);
	if (p->status != q->status) return vcc_fault(s, VCC_STATUS, q->status);
	if (p->cmd != q->cmd) return vcc_fault(s, VCC_CMD, q->cmd);
	if (p->cfg != q->cfg) return vcc_fault(s, VCC_CFG, q->cfg);
	for (unsigned i = 0; i < 3; i++)
		if (p->gdsc[i] != q->gdsc[i]) return vcc_fault(s, vcc_domains[i], q->gdsc[i]);
	for (unsigned i = 0; i < 7; i++)
		if (p->branch[i] != q->branch[i]) return vcc_fault(s, vcc_gates[i], q->branch[i]);
	return valid && q->idle;
}

/* Upgrade a live configuration lease. No extra GCC XO cycle between
 * consuming the initial snapshot and enabling the VIDC domains. */
static inline bool
venus_cc_enable(struct venus_cc *s, unsigned mmcx, bool buses)
{
	if (!s || !s->held || s->step != VCC_ACCESS ||
	    !vcc_valid(s->gbase, s->vbase, mmcx, buses)) return false;
	uintptr_t v = s->vbase;
	s->step = VCC_RECHECK;
	if (!vcc_recheck(s, mmcx, buses)) goto fail;
	if (!s->checked.calibrated && mmcx < 192) {
		vcc_fault(s, VCC_STATUS, s->checked.status);
		goto fail;
	}
	if (!(s->gates & (1u << VCC_GCC_AHB)) && !s->checked.ready) {
		vcc_fault(s, VCC_AHB, s->before.gcc_ahb);
		goto fail;
	}
	s->step = VCC_POWER;
	if (!vcc_gate_on(s, VCC_VIDEO_XO)) goto fail;
	for (unsigned i = 0; i < 3; i++) {
		unsigned r = vcc_domains[i];
		uint32_t d = rd(v + r);
		if ((d & (VCC_HIGH | 7)) != 1) {
			vcc_fault(s, r, d);
			goto fail;
		}
		s->domains++;
		if (!vcc_set(s, r, 1, 0)) goto fail;
		spin_us(1);
		if (!vcc_wait(s, r, VCC_HIGH | 7, VCC_HIGH)) goto fail;
		if (!i && ((s->gates & (1u << VCC_GCC_AHB)) || s->before.boot)) {
			s->retention = true;
			if (!vcc_retain(s, VCC_GCC_AHB, true)) goto fail;
		}
		spin_us(1);
		spin_us(1);
	}
	s->step = VCC_BRIDGE;
	if (!vcc_reset_bridge(s)) goto fail;
	s->step = VCC_AXI;
	for (unsigned i = 0; i < 3; i++)
		if (!vcc_gate_on(s, i)) goto fail;
	s->step = VCC_SOURCE;
	/* Recheck the shared source after GDSC transitions. Reject
	 * any new software vote, reset or unexpected ungated branch. */
	for (unsigned i = VCC_MVSC; i < VCC_VIDEO_XO; i++) {
		uint32_t b = rd(v + vcc_gates[i]);
		if (!vcc_idle_gate(s, i, b)) {
			vcc_fault(s, vcc_gates[i], b);
			goto fail;
		}
	}
	if (!vcc_wait(s, VCC_MODE, ~0u, s->before.mode) ||
	    !vcc_wait(s, VCC_OP, ~0u, 0) || !vcc_wait(s, VCC_USER, 7, s->before.user & 7) ||
	    !vcc_wait(s, VCC_CMD, 0xf3, 0) ||
	    !vcc_wait(s, VCC_CFG, VCC_CFG_MASK, s->before.cfg & VCC_CFG_MASK)) goto fail;
	if (s->before.boot) {
		/* clk_rcg2_prepare: clear HW_CLK_CTRL while still on CXO.
		 * The boot selection is restored before the PLL is stopped. */
		s->rcg = true;
		if (!vcc_set(s, VCC_CFG, VCC_HW_CLK, 0) ||
		    !vcc_set(s, VCC_CMD, VCC_UPDATE, VCC_UPDATE) ||
		    !vcc_wait(s, VCC_CMD, VCC_UPDATE | 0x10, 0)) goto fail;
	}
	s->step = VCC_TRION;
	if (!vcc_pll_start(s, mmcx)) goto fail;
	s->step = VCC_IRIS;
	s->rcg = true;
	if (!vcc_switch(s, 0x103)) goto fail; /* PLL0 MAIN, divide by 2 */
	s->step = VCC_CORE;
	for (unsigned i = VCC_MVSC; i < VCC_VIDEO_XO; i++)
		if (!vcc_gate_on(s, i)) goto fail;
	if (!vcc_wait(s, VCC_CMD, VCC_HIGH | 3, 0) ||
	    !vcc_wait(s, VCC_MODE, VCC_HIGH | 1, VCC_HIGH | 1)) goto fail;
	s->step = VCC_ON;
	return true;
fail:
	(void)venus_cc_off(s);
	return false;
}

static inline bool __attribute__((unused))
venus_cc_on(struct venus_cc *s, uintptr_t g, uintptr_t v, unsigned mmcx, bool buses)
{
	return venus_cc_access(s, g, v, mmcx, buses) && venus_cc_enable(s, mmcx, buses);
}
#endif
