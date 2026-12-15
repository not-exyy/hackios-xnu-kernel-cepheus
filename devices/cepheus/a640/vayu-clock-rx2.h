/* SPDX-License-Identifier: APSL-2.0 */
#include "adreno640_vayu_clock.h"

static uint32_t
v640_rx_read(uint32_t address)
{
	return arc_mmio(address);
}

static void
v640_rx_write(uint32_t address, uint32_t value)
{
	arc_mmio_write(address, value);
}

static void
v640_rx_delay(unsigned us)
{
	const uint64_t end = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0) * us / 1000000;
	while (READ_SYSREG(CNTVCT_EL0) < end) __asm__ volatile ("yield");
}

static void
v640_rx_trial(void)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	static struct a640_vayu_clock_result result;
	staged_data = NULL;
	staged_len = 0;
	if (!arc_lease_owner || !arc_fixture_ready() || !arc_lease_owner->lease ||
	    !str_eq(last_result, "idle") || READ_SYSREG(CNTVCT_EL0) >= arc_lease_deadline) {
		fb_reply("FAIL", "requires the active GPU floor lease");
		return;
	}
	memset(&result, 0, sizeof(result));
	(void)a640_vayu_clock_trial(&io, &result);
	print("vayu-clock: stage=%d xo=%d gmu=%d cfg=%x restored=%d\n", (uint64_t)result.stage,
	    (uint64_t)result.xo_hz, (uint64_t)result.gmu_hz, (uint64_t)result.config, (uint64_t)result.restored);
	if (result.stage && !result.restored) {
		arc_broken = true;
		arc_reset_deadline = READ_SYSREG(CNTVCT_EL0) + 15 * READ_SYSREG(CNTFRQ_EL0);
	}
	staged_data = (const char *)&result;
	staged_len = sizeof(result);
	fb_reply("OKAY", "staged vayu clock trial evidence");
}
