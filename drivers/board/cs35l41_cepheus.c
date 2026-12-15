/* SPDX-License-Identifier: APSL-2.0 */
/*
 * Xiaomi Mi 9 (cepheus, SM8150), bottom speaker only.
 * Adapted from not_exy's HakiOS drivers/audio/hakios.cs35l41.c,
 * 2fad5286e247cacc96d5ccc26f7f4638eb0012c5 (APSL 2.0).
 *
 * The phone's device tree (i2c@890000/cs35l41@40) specifies reset GPIO89
 * active low, IRQ GPIO10, 4000 mA peak boost, 1000 nH and 15 uF. The
 * recovery kernel identifies Cirrus 0x35a40 B0. The alternative TAS2557
 * node on the same bus did not probe. Never configure a different part.
 * Register layout and sequencing follow Linux sound/soc/codecs/cs35l41.c,
 * cs35l41-lib.c and include/sound/cs35l41.h as in the donor.
 *
 * MIUI mixer_paths_overlay_static.xml selects QUAT_MI2S_RX, one 24-bit
 * channel at 48 kHz. The Qualcomm ADSP supplies the 3.072 MHz bit clock.
 * This driver uses ASPRX1 directly. The Cirrus speaker-protection firmware
 * is absent, so sound.c must retain guard.c and conservative attenuation.
 * A fault after reset release latches until reboot, with reset asserted.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "cs35l41_cepheus.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "time.h"

static bool broken, prepared, started, identified, reset_owned;
static volatile bool leaving;
HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

/* SM8150 has separate TLMM tiles. Only the two QUP0 SE4 pins use the
 * common bus helpers. GPIO89 belongs to the north tile. */
#define PIN_SDA                 51u
#define PIN_SCL                 52u
#define PIN_RESET               89u
#define CS_ADDRESS              0x40
#define SDA_PHYS                (0x03d00000UL + 0x1000UL * PIN_SDA)
#define RESET_PHYS              (0x03900000UL + 0x1000UL * PIN_RESET)

static vm_offset_t sda_reg, reset_reg;
#define HAKIOS_TLMM (sda_reg - 0x1000UL * PIN_SDA)
#include "tlmm.h"
#include "i2c_gpio.h"

static struct i2c_gpio bus = { .sda = PIN_SDA, .scl = PIN_SCL };
static uint32_t reset_cfg, reset_io;

static bool
need_pins(void)
{
	const struct hakios_board *board = hakios_board();

	if (!board || strcmp(board->name, "cepheus") || strcmp(board->soc, "sm8150")) {
		return false;
	}
	if (!sda_reg) {
		sda_reg = ml_io_map(SDA_PHYS, 0x1008);
	}
	if (!reset_reg) {
		reset_reg = ml_io_map(RESET_PHYS, 8);
	}
	if (!sda_reg || !reset_reg) {
		say("cs35l41: cannot map GPIO51/52 and GPIO89\n");
		return false;
	}
	return true;
}

static void
pause_ms(uint32_t ms)
{
	hakios_wait_ms(ms, leaving);
}

/* The inherited state seen in the donor's 152738-run.log is two released
 * inputs with external pull-ups, and reset low. Leave a live bus alone. */
static bool
release_reset(void)
{
	const uint32_t busy = CFG_FUNCTION(15) | CFG_OUTPUT | (1u << 11);

	reset_cfg = rd(reset_reg);
	reset_io = rd(reset_reg + 4);
	if (((rd(GPIO_CFG(PIN_SDA)) | rd(GPIO_CFG(PIN_SCL))) & busy) ||
	    (reset_cfg & (CFG_FUNCTION(15) | (1u << 11))) || (reset_io & 1) ||
	    !i2c_gpio_level(PIN_SDA) || !i2c_gpio_level(PIN_SCL)) {
		say("cs35l41: unexpected bus or reset state, leaving pins unchanged\n");
		return false;
	}
	reset_owned = true;
	wr(reset_reg + 4, 0);
	wr(reset_reg, (reset_cfg & ~3u) | CFG_OUTPUT);
	pause_ms(2);
	if (leaving) {
		return false;
	}
	wr(reset_reg + 4, 2);
	pause_ms(2);
	return true;
}

/* Big-endian address, repeated START, big-endian value. The shared I2C
 * helpers restore both pin configurations even when the bus is busy. */
static bool
cs_read(uint32_t reg, uint32_t *value)
{
	bool answered;

	if (!i2c_gpio_take(&bus)) {
		say("cs35l41: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", PIN_SDA,
		    i2c_gpio_level(PIN_SDA), PIN_SCL, i2c_gpio_level(PIN_SCL));
		return false;
	}
	i2c_gpio_start(&bus);
	answered = i2c_gpio_write(&bus, CS_ADDRESS << 1);
	for (int shift = 24; answered && shift >= 0; shift -= 8) {
		answered = i2c_gpio_write(&bus, (uint8_t)(reg >> shift));
	}
	if (answered) {
		i2c_gpio_start(&bus);
		answered = i2c_gpio_write(&bus, CS_ADDRESS << 1 | 1);
	}
	if (answered) {
		uint32_t v = 0;

		for (int i = 0; i < 4; i++) {
			v = v << 8 | i2c_gpio_read(&bus, i < 3);
		}
		*value = v;
	}
	i2c_gpio_stop(&bus);
	i2c_gpio_give_back(&bus);
	return answered;
}

/* ---- the chip's registers (include/sound/cs35l41.h) ------------------------------------------------------- */

#define CS35L41_DEVID           0x00000000
#define CS35L41_REVID           0x00000004
#define CS35L41_IRQ1_STATUS3    0x00010018
#define CS35L41_IRQ1_STATUS4    0x0001001c
#define CS35L41_OTP_BOOT_DONE   0x02            /* of IRQ1_STATUS4 */
#define CS35L41_OTP_BOOT_ERR    0x80000000u     /* of IRQ1_STATUS3 */
#define CS35L41_CHIP_ID         0x35a40

/* A register written: false if nobody answers. */
static bool
cs_write(uint32_t reg, uint32_t value)
{
	bool answered;

	if (!identified || leaving || !i2c_gpio_take(&bus)) {
		return false;
	}
	i2c_gpio_start(&bus);
	answered = i2c_gpio_write(&bus, CS_ADDRESS << 1);
	for (int shift = 24; answered && shift >= 0; shift -= 8) {
		answered = i2c_gpio_write(&bus, (uint8_t)(reg >> shift));
	}
	for (int shift = 24; answered && shift >= 0; shift -= 8) {
		answered = i2c_gpio_write(&bus, (uint8_t)(value >> shift));
	}
	i2c_gpio_stop(&bus);
	i2c_gpio_give_back(&bus);
	return answered;
}

static void
give_up(const char *why)
{
	if (broken) {
		return;
	}
	broken = true;
	if (identified) {
		(void)cs_write(0x00002014 /* PWR_CTRL1 */, 0);
	}
	if (reset_owned) {
		wr(reset_reg + 4, 0);
	}
	identified = prepared = started = false;
	say("cs35l41: %s, amplifier held in reset\n", why);
}

/* written blind (the test key, the patches, the errata), as Linux writes them */
static bool
put_blind(uint32_t reg, uint32_t value)
{
	if (broken) {
		return false;
	}
	if (!cs_write(reg, value)) {
		say("cs35l41: writing %#x to %#x: not acknowledged\n", value, reg);
		give_up("a write was not acknowledged");
		return false;
	}
	return true;
}

/* Preserve the unmasked bits. Check the result unless this is an OTP trim. */
static bool
modify(uint32_t reg, uint32_t mask, uint32_t value, bool blind)
{
	uint32_t now = 0, back = 0, want;

	if (broken) {
		return false;
	}
	if (!cs_read(reg, &now)) {
		say("cs35l41: reading %#x: nobody answers\n", reg);
		give_up("a read was not answered");
		return false;
	}
	want = (now & ~mask) | (value & mask);
	if (want == now) {
		return true;
	}
	if (!put_blind(reg, want)) {
		return false;
	}
	if (blind) {
		return true;
	}
	if (cs_read(reg, &back) && ((back ^ want) & mask) == 0) {
		return true;
	}
	/* Donor log 154641 recorded a transient zero reading of AMP_DIG_VOL_CTRL
	 * after resume. Retry three reads, then one final write and read. */
	{
		uint32_t first = back;

		for (unsigned again = 0; again < 3; again++) {
			pause_ms(1);
			if (cs_read(reg, &back) && ((back ^ want) & mask) == 0) {
				say("cs35l41: register %#x: %#x written, %#x read back, then %#x read again (%u): taken\n", reg, want, first, back,
				    again + 1);
				return true;
			}
		}
		if (put_blind(reg, want) && cs_read(reg, &back) && ((back ^ want) & mask) == 0) {
			say("cs35l41: register %#x: %#x written, %#x read back; written again, %#x: taken\n", reg, want, first, back);
			return true;
		}
		{
			uint32_t id = 0, status = 0;

			(void)cs_read(CS35L41_DEVID, &id);
			(void)cs_read(0x00010010 /* IRQ1_STATUS1 */, &status);
			say("cs35l41: register %#x: %#x written, %#x read back, %#x after writing again (the device id reads %#x, IRQ1_STATUS1 "
			    "%#x)\n", reg, want, first, back, id, status);
		}
	}
	give_up("a write did not read back");
	return false;
}

static bool
update(uint32_t reg, uint32_t mask, uint32_t value)
{
	return modify(reg, mask, value, false);
}

static bool
put(uint32_t reg, uint32_t value)
{
	return update(reg, 0xffffffffu, value);
}

/* the chip's registers (include/sound/cs35l41.h) */
#define CS35L41_OTPID                   0x00000010
#define CS35L41_TEST_KEY_CTL            0x00000040
#define CS35L41_OTP_MEM0                0x00000400
#define CS35L41_PWR_CTRL1               0x00002014      /* [0] GLOBAL_EN */
#define CS35L41_PWR_CTRL2               0x00002018      /* [0] AMP_EN, [5:4] BST_EN */
#define CS35L41_PWR_CTRL3               0x0000201c      /* [4] CLASS H */
#define CS35L41_PLL_CLK_CTRL            0x00002c04
#define CS35L41_GLOBAL_CLK_CTRL         0x00002c0c
#define CS35L41_TST_FS_MON0             0x00002d10
#define CS35L41_BSTCVRT_PEAK_CUR        0x00003808
#define CS35L41_BSTCVRT_COEFF           0x00003810
#define CS35L41_BSTCVRT_SLOPE_LBST      0x00003814
#define CS35L41_BSTCVRT_DCM_CTRL        0x0000381c
#define CS35L41_VIMON_SPKMON_RESYNC     0x00004100
#define CS35L41_VPVBST_FS_SEL           0x00004400
#define CS35L41_SP_ENABLES              0x00004800      /* [16] ASPRX1 */
#define CS35L41_SP_FORMAT               0x00004808
#define CS35L41_SP_FRAME_RX_SLOT        0x00004820
#define CS35L41_SP_RX_WL                0x00004840
#define CS35L41_DAC_PCM1_SRC            0x00004c00
#define CS35L41_ASP_TX3_SRC             0x00004c28
#define CS35L41_ASP_TX4_SRC             0x00004c2c
#define CS35L41_AMP_DIG_VOL_CTRL        0x00006000      /* [13:3] the volume, 0.125 dB, signed; [15] the high-pass on */
#define CS35L41_AMP_GAIN_CTRL           0x00006c04      /* [9:5] AMP_GAIN_PCM */
#define CS35L41_IRQ1_STATUS1            0x00010010
#define CS35L41_IRQ1_MASK1              0x00010110
#define CS35L41_DSP1_CCM_CORE_CTRL      0x02bc1000
#define CS35L41_DSP1_XM_ACCEL_PL0_PRI   0x02bc2020
#define CS35L41_DSP1_YM_ACCEL_PL0_PRI   0x02bc20e0

#define INT1_MASK_DEFAULT               0x7ffcfe3fu
#define PUP_DONE                        0x01000000u
#define PDN_DONE                        0x00800000u
#define STATUS1_FAULTS                  (0x80000000u /* amp short */ | 0x00020000u /* temp */ | 0x40u /* bst ovp */ | \
	                                 0x80u /* bst dcm uvp */ | 0x100u /* bst short */)
#define STATUS1_TEMP_WARN               0x8000u
#define VOL_SHIFT                       3
#define VOL_MASK                        (0x7ffu << VOL_SHIFT)
#define VOL_MUTE                        0x4cfu          /* CS35L41_AMP_PCM_VOL_MUTE */
#define VOL_LOWEST                      816             /* -102 dB, in eighths */
#define ANDROID_GAIN                    17              /* the mixer paths' "AMP PCM Gain": 17.5 dB */

/* Linux's OTP map (cs35l41-lib.c otp_map_1: register, shift, size; register 0: bits skipped) */
struct otp_element {
	uint32_t reg;
	uint8_t shift, size;
};
static const struct otp_element otp_map_1[] = {
	{ 0x2030, 0, 4 }, { 0x2030, 7, 1 }, { 0x208c, 24, 6 }, { 0x2090, 14, 4 }, { 0x2090, 10, 4 },
	{ 0x300c, 11, 4 }, { 0x394c, 23, 2 }, { 0x3950, 0, 7 }, { 0x3950, 8, 7 }, { 0x3950, 16, 8 },
	{ 0x3950, 24, 8 }, { 0x3954, 0, 7 }, { 0x3954, 8, 7 }, { 0x3954, 16, 8 }, { 0x3954, 24, 8 },
	{ 0x3958, 0, 7 }, { 0x3958, 8, 7 }, { 0x3958, 16, 8 }, { 0x3958, 24, 8 }, { 0x395c, 0, 7 }, { 0x395c, 8, 7 },
	{ 0x395c, 16, 8 }, { 0x395c, 24, 8 }, { 0x416c, 0, 8 }, { 0x4160, 0, 7 }, { 0x416c, 8, 8 },
	{ 0x4160, 16, 10 }, { 0x416c, 16, 12 }, { 0x416c, 28, 1 }, { 0x4170, 0, 6 }, { 0x4170, 6, 1 },
	{ 0x4170, 8, 6 }, { 0x4170, 14, 1 }, { 0x4170, 16, 9 }, { 0x4360, 0, 5 }, { 0x4360, 6, 9 }, { 0x4448, 0, 8 },
	{ 0x4448, 8, 8 }, { 0x4448, 16, 8 }, { 0x4448, 24, 8 }, { 0x444c, 0, 3 }, { 0x6e30, 0, 5 }, { 0x6e30, 8, 5 },
	{ 0x6e30, 16, 5 }, { 0x6e30, 24, 5 }, { 0x6e34, 0, 5 }, { 0x6e34, 8, 5 }, { 0x6e34, 16, 5 },
	{ 0x6e34, 24, 5 }, { 0x6e38, 0, 5 }, { 0x6e38, 8, 5 }, { 0x6e38, 16, 5 }, { 0x6e38, 24, 5 },
	{ 0x6e3c, 0, 5 }, { 0x6e3c, 8, 5 }, { 0x6e3c, 16, 5 }, { 0x6e3c, 24, 5 }, { 0x6e40, 0, 5 }, { 0x6e40, 8, 5 },
	{ 0x6e40, 16, 5 }, { 0x6e40, 24, 5 }, { 0x6e44, 0, 5 }, { 0x6e48, 0, 10 }, { 0x6e48, 10, 10 },
	{ 0x6e48, 20, 10 }, { 0x6e4c, 0, 10 }, { 0x6e4c, 10, 10 }, { 0x6e4c, 20, 10 }, { 0x6e50, 0, 10 },
	{ 0x6e50, 10, 10 }, { 0x6e50, 20, 10 }, { 0x6e54, 0, 10 }, { 0x6e54, 10, 10 }, { 0x6e54, 20, 10 },
	{ 0x6e58, 0, 10 }, { 0x6e58, 10, 10 }, { 0x6e58, 20, 10 }, { 0x6e5c, 0, 10 }, { 0x6e5c, 10, 10 },
	{ 0x6e5c, 20, 10 }, { 0x6e60, 0, 10 }, { 0x6e60, 10, 10 }, { 0x6e60, 20, 10 }, { 0x6e64, 0, 10 },
	{ 0x7418, 7, 5 }, { 0x741c, 0, 5 }, { 0x741c, 11, 4 }, { 0x741c, 19, 4 }, { 0x7434, 17, 1 },
	{ 0x7434, 18, 7 }, { 0x7068, 0, 9 }, { 0x410c, 7, 1 }, { 0x400c, 0, 7 }, { 0x0000, 0, 1 },
	{ 0x00017040, 0, 8 }, { 0x00017040, 8, 8 }, { 0x00017040, 16, 8 }, { 0x00017040, 24, 8 },
	{ 0x00017044, 0, 24 },
};

/* OTP 1 (the donor phone) and 8 use the same map. Other OTP layouts
 * belong to unverified variants. Reject them before any settings write. */
static bool
identify(void)
{
	uint32_t status = 0, errors = 0, id = 0, rev = 0, otp = 0;

	for (unsigned ms = 0; ms < 100 && !leaving; ms++) {
		if (cs_read(CS35L41_IRQ1_STATUS4, &status) && (status & CS35L41_OTP_BOOT_DONE)) {
			break;
		}
		pause_ms(1);
	}
	bool ok = !leaving && (status & CS35L41_OTP_BOOT_DONE) &&
	    cs_read(CS35L41_IRQ1_STATUS3, &errors) && !(errors & CS35L41_OTP_BOOT_ERR) &&
	    cs_read(CS35L41_DEVID, &id) && id == CS35L41_CHIP_ID &&
	    cs_read(CS35L41_REVID, &rev) && rev == 0xb0 &&
	    cs_read(CS35L41_OTPID, &otp) && (otp == 1 || otp == 8);
	say("cs35l41: status4 %#x status3 %#x, ID %#x revision %#x OTP %#x (%s)\n",
	    status, errors, id, rev, otp, ok ? "matched B0" : "refused");
	return ok;
}

static bool
otp_unpack(void)
{
	const struct otp_element *map = otp_map_1;
	const unsigned count = sizeof(otp_map_1) / sizeof(otp_map_1[0]);
	uint32_t mem[32], bit_offset = 16, word = 2, written = 0;

	for (unsigned i = 0; i < 32; i++) {
		if (!cs_read(CS35L41_OTP_MEM0 + 4 * i, &mem[i])) {
			give_up("the OTP cannot be read");
			return false;
		}
	}
	for (unsigned i = 0; i < count; i++) {
		uint32_t size = map[i].size, value = 0;

		if (word >= 32) {
			give_up("the OTP map runs past the OTP");
			return false;
		}
		if (bit_offset + size >= 33) {          /* (Linux: bit_offset + size - 1 >= 32) */
			value = (mem[word] >> bit_offset);
			if (word + 1 >= 32) {
				give_up("the OTP map runs past the OTP");
				return false;
			}
			word++;
			value |= (mem[word] & (0xffffffffu >> (64 - bit_offset - size))) << (32 - bit_offset);
			bit_offset = bit_offset + size - 32;
		} else if (size != 0) {
			value = (mem[word] >> bit_offset) & (0xffffffffu >> (32 - size));
			bit_offset += size;
		}
		if (bit_offset == 32) {
			bit_offset = 0;
			word++;
		}
		if (map[i].reg != 0 && size != 0) {
			uint32_t mask = (0xffffffffu >> (32 - size)) << map[i].shift;

			/* (as Linux: regmap_update_bits, nothing read back) */
			if (!modify(map[i].reg, mask, value << map[i].shift, true)) {
				return false;
			}
			written++;
		}
	}
	say("cs35l41: loaded %u OTP trim fields\n", written);
	return true;
}

static uint32_t volume_now = VOL_LOWEST + 1;    /* eighths of a dB under 0 dB; VOL_LOWEST + 1: muted */

static bool
volume_put(uint32_t below)
{
	uint32_t field = below > VOL_LOWEST ? VOL_MUTE : (uint32_t)(-(int32_t)below) & 0x7ffu;

	if (!update(CS35L41_AMP_DIG_VOL_CTRL, VOL_MASK, field << VOL_SHIFT)) {
		return false;
	}
	volume_now = below > VOL_LOWEST ? VOL_LOWEST + 1 : below;
	return true;
}

bool
hakios_cs35l41_prepare(void)
{
	static const uint32_t errata_b0[][2] = {
		{ CS35L41_VIMON_SPKMON_RESYNC, 0 }, { 0x00004310, 0 }, { CS35L41_VPVBST_FS_SEL, 0 }, { CS35L41_BSTCVRT_DCM_CTRL, 0x51 },
		{ CS35L41_DSP1_YM_ACCEL_PL0_PRI, 0 }, { CS35L41_DSP1_XM_ACCEL_PL0_PRI, 0 }, { CS35L41_PWR_CTRL2, 0 },
		{ CS35L41_AMP_GAIN_CTRL, 0 }, { CS35L41_ASP_TX3_SRC, 0 }, { CS35L41_ASP_TX4_SRC, 0 },
	};

	if (leaving || broken) {
		return false;
	}
	if (prepared) {
		return true;
	}
	if (!need_pins() || !release_reset()) {
		return false;
	}
	if (!identify()) {
		give_up("chip or OTP validation failed");
		return false;
	}
	identified = true;
	if (!put_blind(CS35L41_TEST_KEY_CTL, 0x55) || !put_blind(CS35L41_TEST_KEY_CTL, 0xaa)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(errata_b0) / sizeof(errata_b0[0]); i++) {
		if (!put_blind(errata_b0[i][0], errata_b0[i][1])) {
			return false;
		}
	}
	if (!put_blind(CS35L41_DSP1_CCM_CORE_CTRL, 0) || !otp_unpack() ||
	    !put_blind(CS35L41_TEST_KEY_CTL, 0xcc) || !put_blind(CS35L41_TEST_KEY_CTL, 0x33)) {
		return false;
	}
	say("cs35l41: the boost (1000 nH, 15 uF, 4000 mA), the ASP (I2S, 48 kHz, 32-bit slots of 24-bit words, RX1 slot 0), the "
	    "PLL from the 3.072 MHz bit clock, gain 17, muted, ASPRX1 to the PCM, class H\n");
	if (!put(CS35L41_IRQ1_MASK1, INT1_MASK_DEFAULT) ||
	    /* cs35l41_boost_config(1000, 15, 4000): k1 0x24, k2 0x24, slope 0x75, lbst 0, ipk (4000 - 1600) / 50 + 0x10 */
	    !update(CS35L41_BSTCVRT_COEFF, 0xffff, 0x24 | 0x24 << 8) ||
	    !update(CS35L41_BSTCVRT_SLOPE_LBST, 0xff03, 0x75 << 8 | 0) ||
	    !update(CS35L41_BSTCVRT_PEAK_CUR, 0x7f, (4000 - 1600) / 50 + 0x10) ||
	    !update(CS35L41_PWR_CTRL2, 0x30, 2 << 4) ||
	    /* cs35l41_set_dai_fmt(CBC_CFC | I2S | NB_NF): the format 2, nothing ours */
	    !update(CS35L41_SP_FORMAT, 0x10 | 0x01 | 0x0700 | 0x04 | 0x40, 2 << 8) ||
	    /* cs35l41_pcm_hw_params: 48 kHz (0x03); the RX slot 32 bits wide, the word 24 */
	    !update(CS35L41_GLOBAL_CLK_CTRL, 0x1f, 0x03) ||
	    !update(CS35L41_SP_FORMAT, 0xff000000u, 32u << 24) ||
	    !update(CS35L41_SP_RX_WL, 0x3f, 24) ||
	    !update(CS35L41_SP_FRAME_RX_SLOT, 0x3f, 0) ||
	    /* cs35l41_component_set_sysclk(SCLK, 3072000): open loop, the reference 0x21, off, from SCLK, closed loop, on */
	    !update(CS35L41_PLL_CLK_CTRL, 0x0800, 0x0800) ||
	    !update(CS35L41_PLL_CLK_CTRL, 0x07e0, 0x21 << 5) ||
	    !update(CS35L41_PLL_CLK_CTRL, 0x0010, 0) ||
	    !update(CS35L41_PLL_CLK_CTRL, 0x0007, 0) ||
	    !update(CS35L41_PLL_CLK_CTRL, 0x0800, 0) ||
	    !update(CS35L41_PLL_CLK_CTRL, 0x0010, 0x0010) ||
	    /* cs35l41_dai_set_sysclk(3072000) */
	    !put(CS35L41_TST_FS_MON0, 28 | (44u << 12 & 0x00fff800u)) ||
	    !update(CS35L41_AMP_GAIN_CTRL, 0x3e0, ANDROID_GAIN << 5) ||
	    !volume_put(VOL_LOWEST + 1) ||
	    !update(CS35L41_DAC_PCM1_SRC, 0xff, 0x08) ||
	    !update(CS35L41_SP_ENABLES, 1u << 16, 1u << 16) ||
	    !update(CS35L41_PWR_CTRL3, 1u << 4, 1u << 4)) {
		return false;
	}
	prepared = true;
	say("cs35l41: PREPARED: powered down, muted\n");
	return true;
}

bool
hakios_cs35l41_start(void)
{
	uint32_t status = 0;

	if (broken || !prepared) {
		return false;
	}
	if (started) {
		return true;
	}
	/* cs35l41_main_amp_event(PRE_PMU): the power-up patch, then cs35l41_global_enable() for the internal boost */
	if (!put_blind(CS35L41_TEST_KEY_CTL, 0x55) || !put_blind(CS35L41_TEST_KEY_CTL, 0xaa) ||
	    !put_blind(0x00002084, 0x002f1aa0) || !put_blind(CS35L41_TEST_KEY_CTL, 0xcc) || !put_blind(CS35L41_TEST_KEY_CTL, 0x33) ||
	    !update(CS35L41_PWR_CTRL1, 1, 1)) {
		return false;
	}
	for (unsigned ms = 0; ms < 100 && !(cs_read(CS35L41_IRQ1_STATUS1, &status) && (status & PUP_DONE)); ms++) {
		pause_ms(1);
	}
	if (status & STATUS1_FAULTS) {
		give_up("fault at power-up");
		return false;
	}
	if (!(status & PUP_DONE)) {
		say("cs35l41: no \"power-up done\" within 100 ms (IRQ1_STATUS1 %#x): is the bit clock running?\n", status);
		give_up("it did not power up");
		return false;
	}
	if (!put_blind(CS35L41_IRQ1_STATUS1, PUP_DONE) || !update(CS35L41_PWR_CTRL2, 1, 1) ||
	    !hakios_cs35l41_healthy()) {
		return false;
	}
	started = true;
	say("cs35l41: STARTED (IRQ1_STATUS1 %#x): powered up, the amplifier on, muted\n", status);
	return true;
}

bool
hakios_cs35l41_volume(uint32_t below, uint32_t step_ms)
{
	uint32_t target = below > VOL_LOWEST ? VOL_LOWEST + 1 : below;

	if (broken || !started) {
		return false;
	}
	if (target < HAKIOS_CS35L41_MIN_BELOW) {
		target = HAKIOS_CS35L41_MIN_BELOW;
	}
	while (volume_now != target) {
		uint32_t next;

		if (volume_now > target) {
			next = volume_now - target > 48 ? volume_now - 48 : target;
			if (volume_now == VOL_LOWEST + 1) {
				next = target + 48 * 4 < VOL_LOWEST ? target + 48 * 4 : target; /* from mute: 24 dB above the end at most */
				next = next > VOL_LOWEST ? VOL_LOWEST : next;
			}
		} else {
			next = target - volume_now > 48 ? volume_now + 48 : target;
		}
		/* Match the board sound worker's fault checks during long fades.
		 * A short fade needs one additional status read at the end. */
		if (!volume_put(next) || ((step_ms >= 10 || next == target) && !hakios_cs35l41_healthy())) {
			return false;
		}
		if (volume_now != target && step_ms != 0) {
			pause_ms(step_ms);
		}
	}
	return true;
}

static uint32_t warnings;

/* Observe the live path once after the fade. No register writes or IRQ
 * acknowledgements here. Normal fault polling continues independently. */
void
hakios_cs35l41_tone_status(void)
{
	uint32_t pwr1, pwr2, pll, asp, format, slot, wl, pcm, gain, volume, irq;

	if (!started || broken || leaving) {
		return;
	}
	if (!cs_read(CS35L41_PWR_CTRL1, &pwr1) || !cs_read(CS35L41_PWR_CTRL2, &pwr2) ||
	    !cs_read(CS35L41_PLL_CLK_CTRL, &pll) || !cs_read(CS35L41_SP_ENABLES, &asp) ||
	    !cs_read(CS35L41_SP_FORMAT, &format) || !cs_read(CS35L41_SP_FRAME_RX_SLOT, &slot) ||
	    !cs_read(CS35L41_SP_RX_WL, &wl) || !cs_read(CS35L41_DAC_PCM1_SRC, &pcm) ||
	    !cs_read(CS35L41_AMP_GAIN_CTRL, &gain) || !cs_read(CS35L41_AMP_DIG_VOL_CTRL, &volume) ||
	    !cs_read(CS35L41_IRQ1_STATUS1, &irq)) {
		say("cs35l41: tone readback incomplete\n");
		return;
	}
	say("cs35l41: tone PWR1=%#x PWR2=%#x PLL=%#x SP_ENABLES=%#x FORMAT=%#x RX_SLOT=%#x RX_WL=%#x "
	    "PCM1_SRC=%#x GAIN=%#x DIG_VOL=%#x field=%#x requested_below=%u IRQ1_STATUS1=%#x\n",
	    pwr1, pwr2, pll, asp, format, slot, wl, pcm, gain, volume, (volume & VOL_MASK) >> VOL_SHIFT, volume_now, irq);
}

bool
hakios_cs35l41_healthy(void)
{
	uint32_t status = 0;

	if (broken || !prepared) {
		return false;
	}
	if (!cs_read(CS35L41_IRQ1_STATUS1, &status)) {
		give_up("its status cannot be read");
		return false;
	}
	if (status & STATUS1_FAULTS) {
		say("cs35l41: IRQ1_STATUS1 %#x: A FAULT (%s%s%s%s%s)\n", status, status & 0x80000000u ? "the amplifier's short circuit " : "",
		    status & 0x00020000u ? "over-temperature " : "", status & 0x40u ? "the boost's over-voltage " : "",
		    status & 0x80u ? "the boost's under-voltage " : "", status & 0x100u ? "the boost's short circuit" : "");
		give_up("a fault");
		return false;
	}
	warnings = status & STATUS1_TEMP_WARN;
	return true;
}

uint32_t
hakios_cs35l41_monitor(bool tell)
{
	if (warnings && tell) {
		say("cs35l41: a temperature warning: 6 dB less\n");
	}
	return warnings ? 48 : 0;
}

void
hakios_cs35l41_stop(void)
{
	uint32_t status = 0;

	if (broken || !started) {
		return;
	}
	(void)hakios_cs35l41_volume(VOL_LOWEST + 1, 1);
	/* the amplifier off, then cs35l41_global_enable(0) and the power-down patch (POST_PMD) */
	if (!update(CS35L41_PWR_CTRL2, 1, 0) || !update(CS35L41_PWR_CTRL1, 1, 0)) {
		return;
	}
	for (unsigned ms = 0; ms < 100 && !(cs_read(CS35L41_IRQ1_STATUS1, &status) && (status & PDN_DONE)); ms++) {
		pause_ms(1);
	}
	if (!(status & PDN_DONE) || (status & STATUS1_FAULTS)) {
		give_up("power-down failed or amplifier fault");
		return;
	}
	(void)put_blind(CS35L41_IRQ1_STATUS1, PDN_DONE);
	(void)put_blind(CS35L41_TEST_KEY_CTL, 0x55);
	(void)put_blind(CS35L41_TEST_KEY_CTL, 0xaa);
	(void)put_blind(0x00002084, 0x002f1aa3);
	(void)put_blind(CS35L41_TEST_KEY_CTL, 0xcc);
	(void)put_blind(CS35L41_TEST_KEY_CTL, 0x33);
	started = false;
	if (!broken) {
		say("cs35l41: stopped, muted and powered down\n");
	}
}

bool
hakios_cs35l41_muted(void)
{
	return !started || volume_now > VOL_LOWEST;
}

void
hakios_cs35l41_quiesce(void)
{
	/* A panic may interrupt a bus transfer. Reset needs no I2C, locks or
	 * sleeping, even if the transfer was interrupted with a line low. */
	leaving = true;
	if (reset_owned) {
		wr(reset_reg + 4, 0);
	}
	prepared = started = identified = false;
}

void
hakios_cs35l41_init(void)
{
	uint32_t probe = 0, sound = 0;

	if (!PE_parse_boot_argn("speaker_probe", &probe, sizeof(probe)) ||
	    (probe != 1 && probe != 2) || broken || leaving || reset_owned) {
		return;
	}
	PE_parse_boot_argn("sound", &sound, sizeof(sound));
	if (sound >= 3 || !need_pins()) {
		return;
	}
	say("cs35l41: GPIO51 SDA cfg=%#x io=%#x, GPIO52 SCL cfg=%#x io=%#x, GPIO89 reset cfg=%#x io=%#x\n",
	    rd(GPIO_CFG(PIN_SDA)), rd(GPIO_IO(PIN_SDA)), rd(GPIO_CFG(PIN_SCL)), rd(GPIO_IO(PIN_SCL)),
	    rd(reset_reg), rd(reset_reg + 4));
	/* Level 1 reads only TLMM. Level 2 changes reset briefly and reads
	 * amplifier registers without ever enabling register writes. */
	if (probe == 2 && release_reset()) {
		(void)identify();
		wr(reset_reg + 4, 0);
		wr(reset_reg + 4, reset_io & 2);
		wr(reset_reg, reset_cfg);
		reset_owned = false;
		say("cs35l41: ID probe complete, pins restored\n");
	}
}
