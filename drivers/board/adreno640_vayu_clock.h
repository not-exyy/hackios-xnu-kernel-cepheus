/* SPDX-License-Identifier: APSL-2.0
 * SM8150 GMU clock sequence and frequency counter adapted from HakiOS vayu
 * xnu/lines/ios27/files/bsd/dev/vayu_adreno.c at 60f670732934b9a6e33679affceb7088668a8764.
 * Cepheus changes: require an external ACTIVE floor lease, leave CM3 and GX
 * alone, check the measured GMU clock, and restore the acquired controls.
 */
#ifndef HAKIOS_ADRENO640_VAYU_CLOCK_H
#define HAKIOS_ADRENO640_VAYU_CLOCK_H

#define V640_BIT_OFF (1u << 31)

enum {
	V640_GCC = 0x100000, V640_CC = 0x2c90000,
	V640_GPLL_VOTE = V640_GCC + 0x52004, V640_CFG_AHB = V640_GCC + 0x71004,
	V640_CX = V640_CC + 0x106c, V640_CX_ACK = V640_CC + 0x1540,
	V640_CXO = V640_CC + 0x109c, V640_CX_GMU = V640_CC + 0x1098,
	V640_CMD = V640_CC + 0x1120, V640_CFG = V640_CMD + 4,
	V640_BIT_ON = 1u, V640_GPLL_GPU = 1u << 16,
	V640_RCG_MASK = 0x371f, V640_RCG_200 = 0x602,
	V640_GCC_DEBUG_CTL = V640_GCC + 0x62038, V640_GCC_DEBUG_STATUS = V640_GCC + 0x6203c,
};

struct a640_vayu_clock_io {
	uint32_t (*read)(uint32_t address);
	void (*write)(uint32_t address, uint32_t value);
	void (*delay_us)(unsigned us);
};

struct a640_vayu_clock_result {
	uint32_t stage, xo_hz, gmu_hz, config, restored;
};

static bool
v640_wait(const struct a640_vayu_clock_io *io, uint32_t address, uint32_t mask, uint32_t value)
{
	for (unsigned i = 0; i < 2000; ++i) {
		uint32_t word = io->read(address);
		if (word == UINT32_MAX) return false;
		if ((word & mask) == value) return true;
		io->delay_us(10);
	}
	return false;
}

static void
v640_bits(const struct a640_vayu_clock_io *io, uint32_t address, uint32_t mask, uint32_t bits)
{
	uint32_t old = io->read(address);
	uint32_t value = (old & ~mask) | (bits & mask);
	if (old != value) io->write(address, value);
}

static uint32_t
v640_measure_count(const struct a640_vayu_clock_io *io, uint32_t ticks)
{
	const uint32_t done = 1u << 25;
	io->write(V640_GCC_DEBUG_CTL, ticks);
	if (!v640_wait(io, V640_GCC_DEBUG_STATUS, done, 0)) return UINT32_MAX;
	io->write(V640_GCC_DEBUG_CTL, ticks | 1u << 20);
	if (!v640_wait(io, V640_GCC_DEBUG_STATUS, done, done)) return UINT32_MAX;
	return io->read(V640_GCC_DEBUG_STATUS) & 0x1ffffff;
}

static uint32_t
v640_measure(const struct a640_vayu_clock_io *io, uint32_t selection)
{
	const uint32_t address[] = { V640_CC + 0x1568, V640_CC + 0x10fc, V640_CC + 0x1100,
	    V640_GCC + 0x62000, V640_GCC + 0x62004, V640_GCC + 0x62008, V640_GCC + 0x43008 };
	const uint32_t mask[] = { 0xff, 0xf, 1, 0x3ff, 0xf, 1, 1 };
	const uint32_t value[] = { selection, 1, 1, 0x162, 1, 1, 1 };
	uint32_t saved[7];
	uint32_t control = io->read(V640_GCC_DEBUG_CTL);
	if (control & (1u << 20)) return 0;
	for (unsigned i = 0; i < 7; ++i) {
		saved[i] = io->read(address[i]);
		if (saved[i] == UINT32_MAX) return 0;
	}
	for (unsigned i = 0; i < 7; ++i) v640_bits(io, address[i], mask[i], value[i]);
	uint32_t brief = v640_measure_count(io, 0x1000);
	uint32_t full = brief == UINT32_MAX ? UINT32_MAX : v640_measure_count(io, 0x10000);
	io->write(V640_GCC_DEBUG_CTL, control);
	for (unsigned i = 7; i > 0; --i) v640_bits(io, address[i - 1], mask[i - 1], saved[i - 1]);
	if (full == UINT32_MAX || full == brief) return 0;
	return (uint32_t)(((uint64_t)full * 10 + 15) * 19200000 / (0x10000 * 10 + 35));
}

static bool
v640_root(const struct a640_vayu_clock_io *io, uint32_t cfg)
{
	v640_bits(io, V640_CFG, V640_RCG_MASK, cfg);
	io->write(V640_CMD, (io->read(V640_CMD) & ~V640_BIT_OFF) | 1u);
	return v640_wait(io, V640_CMD, 1, 0) && (io->read(V640_CFG) & V640_RCG_MASK) == (cfg & V640_RCG_MASK);
}

static bool
a640_vayu_clock_trial(const struct a640_vayu_clock_io *io, struct a640_vayu_clock_result *r)
{
	if ((io->read(V640_CFG_AHB) & (V640_BIT_ON | V640_BIT_OFF)) != 1 ||
	    io->read(V640_CX) != 0x222001 || io->read(V640_CX_ACK) != 0x5ff4) return false;
	bool root_changed = false, clocks_changed = false, restored = true;
	uint32_t pll = io->read(V640_GPLL_VOTE), cfg = 0, cxo = 0, branch = 0;
	if (pll == UINT32_MAX) return false;
	r->stage = 1;
	v640_bits(io, V640_CX, 1, 0);
	if (!v640_wait(io, V640_CX_ACK, V640_BIT_OFF, V640_BIT_OFF)) goto restore;
	if ((io->read(V640_CX) & (V640_BIT_OFF | 3)) != V640_BIT_OFF) goto restore;
	cfg = io->read(V640_CFG);
	cxo = io->read(V640_CXO);
	branch = io->read(V640_CX_GMU);
	if (cfg == UINT32_MAX || cxo == UINT32_MAX || branch == UINT32_MAX ||
	    (io->read(V640_CMD) & 3) || (branch & (V640_BIT_OFF | 1)) != V640_BIT_OFF) goto restore;
	r->stage = 2;
	v640_bits(io, V640_GPLL_VOTE, V640_GPLL_GPU, V640_GPLL_GPU);
	root_changed = true;
	if (!(io->read(V640_GPLL_VOTE) & V640_GPLL_GPU) || !v640_root(io, V640_RCG_200)) goto restore;
	r->config = io->read(V640_CFG);
	r->stage = 3;
	clocks_changed = true;
	v640_bits(io, V640_CXO, 1, 1);
	v640_bits(io, V640_CX_GMU, 1, 1);
	if (!v640_wait(io, V640_CXO, V640_BIT_OFF, 0) || !v640_wait(io, V640_CX_GMU, V640_BIT_OFF, 0)) goto restore;
	r->stage = 4;
	r->xo_hz = v640_measure(io, 0x19);
	if (r->xo_hz < 18600000 || r->xo_hz > 19800000) goto restore;
	r->gmu_hz = v640_measure(io, 0x18);
	if (r->gmu_hz >= 196000000 && r->gmu_hz <= 204000000) r->stage = 5;
restore:
	if (clocks_changed) {
		v640_bits(io, V640_CX_GMU, 1, branch);
		v640_bits(io, V640_CXO, 1, cxo);
		restored = v640_wait(io, V640_CX_GMU, V640_BIT_OFF | 1, branch & (V640_BIT_OFF | 1)) &&
		    v640_wait(io, V640_CXO, 1, cxo & 1);
	}
	if (root_changed && (!restored || !v640_wait(io, V640_CMD, 1, 0) || !v640_root(io, cfg))) return false;
	v640_bits(io, V640_GPLL_VOTE, V640_GPLL_GPU, pll);
	v640_bits(io, V640_CX, 1, 1);
	r->restored = v640_wait(io, V640_CX, UINT32_MAX, 0x222001) &&
	    v640_wait(io, V640_CX_ACK, UINT32_MAX, 0x5ff4) &&
	    (io->read(V640_GPLL_VOTE) & V640_GPLL_GPU) == (pll & V640_GPLL_GPU);
	return r->stage == 5 && r->restored;
}
#endif
