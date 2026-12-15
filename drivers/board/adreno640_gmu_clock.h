/* SPDX-License-Identifier: APSL-2.0
 * SM8150 GPUCC clk_rcg2 CMD_ROOT_EN, with both GMU child branches halted.
 * No RCG update, parent change, child enable or GMU reset access.
 */
#ifndef HAKIOS_ADRENO640_GMU_CLOCK_H
#define HAKIOS_ADRENO640_GMU_CLOCK_H
#include "adreno640_gmu_sample.h"

#define A640_ROOT_FORCE 2u
#define A640_ROOT_OFF (1u << 31)
#define A640_ROOT_CMD_OFF 0x1120u

struct a640_clock_access { vm_offset_t cfg, gdscr; };

static bool
a640_clock_held(void *context)
{
	struct a640_clock_access *a = context;
	struct a640_cx_sample s;
	return a640_cx_read(a->cfg, a->gdscr, &s) && s.gdscr != ~0u && s.hw != ~0u &&
	    !(s.gdscr & (A640_CX_SW_COLLAPSE | A640_CX_HW_CONTROL)) &&
	    (s.gdscr & s.hw & A640_CX_PWR_ON);
}

static uint32_t
a640_clock_read_word(void *context, unsigned offset)
{
	struct a640_clock_access *a = context;
	return rd(a->gdscr + (vm_offset_t)offset - 0x106cu);
}

static bool
a640_clock_wait_root(struct a640_clock_access *a, bool on, uint32_t *last)
{
	for (unsigned i = 0; i < 500; i++) {
		if (!a640_clock_held(a))
			return false;
		*last = a640_clock_read_word(a, A640_ROOT_CMD_OFF);
		if (*last == ~0u || (*last & 1u))
			return false;
		if ((*last & (A640_ROOT_FORCE | A640_ROOT_OFF)) ==
		    (on ? A640_ROOT_FORCE : A640_ROOT_OFF))
			return true;
		spin_us(1);
	}
	return false;
}

static void
a640_gmu_clock_trial(vm_offset_t cfg, vm_offset_t gdscr)
{
	struct a640_clock_access a = { cfg, gdscr };
	struct a640_clock_state before, after;
	enum a640_clock_sample_result sample =
	    a640_gmu_clock_sample(&a, a640_clock_held, a640_clock_read_word, &before);
	if (sample != A640_CLOCK_STABLE) {
		printf("adreno: A640 GMU root skipped: unstable GPUCC sample %u\n", (unsigned)sample);
		return;
	}
	printf("adreno: A640 GMU root initial CMD=%#x CFG=%#x CX_GMU=%#x GX_GMU=%#x CXO=%#x\n",
	    before.word[A640_GMU_ROOT_CMD], before.word[A640_GMU_ROOT_CFG],
	    before.word[A640_GMU_CX_BRANCH], before.word[A640_GMU_GX_BRANCH], before.word[A640_GMU_XO_BRANCH]);
	if (before.word[A640_GMU_ROOT_CMD] != A640_ROOT_OFF || before.word[A640_GMU_ROOT_CFG] != 0 ||
	    a640_gmu_branch_state(before.word[A640_GMU_CX_BRANCH]) != A640_BRANCH_HALTED ||
	    a640_gmu_branch_state(before.word[A640_GMU_GX_BRANCH]) != A640_BRANCH_HALTED) {
		printf("adreno: A640 GMU root skipped: need idle XO root and two halted GMU branches\n");
		return;
	}

	const vm_offset_t cmd = gdscr + A640_ROOT_CMD_OFF - 0x106cu;
	uint32_t last = before.word[A640_GMU_ROOT_CMD];
	printf("adreno: A640 GMU root requesting isolated XO clock\n");
	if (a640_gmu_clock_sample(&a, a640_clock_held, a640_clock_read_word, &after) != A640_CLOCK_STABLE ||
	    memcmp(&before, &after, sizeof(before))) {
		printf("adreno: A640 GMU root skipped: precondition changed\n");
		return;
	}
	wr(cmd, before.word[A640_GMU_ROOT_CMD] | A640_ROOT_FORCE);
	bool ack = a640_clock_wait_root(&a, true, &last);
	/* Re-read the current word. Avoid replaying a pending UPDATE (command
	 * bit 0) or writing an inaccessible register during cleanup. */
	bool released = false;
	for (unsigned i = 0; i < 500; i++) {
		if (a640_clock_held(&a)) {
			uint32_t value = rd(cmd);
			if (value != ~0u && !(value & 1u)) {
				if (value & A640_ROOT_FORCE)
					wr(cmd, value & ~A640_ROOT_FORCE);
				released = a640_clock_wait_root(&a, false, &value);
				break;
			}
		}
		spin_us(1);
	}
	bool restored = released &&
	    a640_gmu_clock_sample(&a, a640_clock_held, a640_clock_read_word, &after) == A640_CLOCK_STABLE &&
	    !memcmp(&before, &after, sizeof(before));
	printf("adreno: A640 GMU root on=%u restored=%u CMD_at_poll=%#x\n",
	    (unsigned)ack, (unsigned)restored, last);
}
#endif
