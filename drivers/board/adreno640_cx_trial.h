/* SPDX-License-Identifier: APSL-2.0
 * Cepheus opt-in test, based on the Desktop donor's step_cx_power() and
 * release in gpu_block_stop(). Only the GPUCC CX switch is operated.
 */
#ifndef HAKIOS_ADRENO640_CX_TRIAL_H
#define HAKIOS_ADRENO640_CX_TRIAL_H

#define A640_CX_GDSCR_PHYS  0x02c9106cul
#define A640_CX_HW_PHYS     0x02c91540ul
#define A640_CX_GDSCR_OFF   0x00222001u
#define A640_CX_HW_OFF      0x00005ff4u
#define A640_CX_PWR_ON      (1u << 31)
#define A640_CX_HW_CONTROL  (1u << 1)
#define A640_CX_SW_COLLAPSE 1u

struct a640_cx_sample { uint32_t gdscr, hw; };

static bool
a640_cfg_ahb_on(vm_offset_t cfg)
{
	return (rd(cfg) & (CBCR_ENABLE | CBCR_OFF)) == CBCR_ENABLE;
}

static bool
a640_cx_read(vm_offset_t cfg, vm_offset_t gdscr, struct a640_cx_sample *s)
{
	if (!a640_cfg_ahb_on(cfg)) {
		printf("adreno: A640 CX trial: CFG_AHB unavailable\n");
		return false;
	}
	s->gdscr = rd(gdscr);
	s->hw = rd(gdscr + A640_CX_HW_PHYS - A640_CX_GDSCR_PHYS);
	return true;
}

static bool
a640_cx_off(struct a640_cx_sample s)
{
	return s.gdscr == A640_CX_GDSCR_OFF && s.hw == A640_CX_HW_OFF;
}

static bool
a640_cx_wait(vm_offset_t cfg, vm_offset_t gdscr, bool on, struct a640_cx_sample *s)
{
	unsigned polls = on ? 500 : 1000;
	for (unsigned i = 0; i < polls; i++) {
		if (!a640_cx_read(cfg, gdscr, s)) {
			return false;
		}
		if (on) {
			if (!(s->gdscr & (A640_CX_SW_COLLAPSE | A640_CX_HW_CONTROL)) &&
			    (s->gdscr & s->hw & A640_CX_PWR_ON)) {
				return true;
			}
		} else if (a640_cx_off(*s)) {
			return true;
		}
		spin_us(100);
	}
	return false;
}

#include "adreno640_gmu_clock.h"
#include "adreno640_gmu_parent.h"

enum a640_cx_test { A640_CX_ONLY, A640_CX_ROOT, A640_CX_PARENT };

static void
adreno640_cx_trial(vm_offset_t cfg, enum a640_cx_test test)
{
	struct a640_cx_sample s = { 0 };
	struct a640_parent_watch parent = { 0 };
	bool restored = false;
	const vm_offset_t page = A640_CX_GDSCR_PHYS & ~(vm_offset_t)PAGE_MASK;
	const vm_size_t size = round_page(A640_CX_HW_PHYS + sizeof(uint32_t) - page);

	if (!a640_cfg_ahb_on(cfg)) {
		printf("adreno: A640 CX trial: CFG_AHB unavailable before GPUCC\n");
		return;
	}
	vm_offset_t mapped = ml_io_map_unmappable(page, size, VM_WIMG_IO);
	if (!mapped) {
		printf("adreno: A640 CX trial: GPUCC mapping failed\n");
		return;
	}
	const vm_offset_t gdscr = mapped + (A640_CX_GDSCR_PHYS - page);
	printf("adreno: A640 CX trial: sampling GPUCC CX GDSCR and HW_CTRL\n");
	if (!a640_cx_read(cfg, gdscr, &s)) {
		goto done;
	}
	printf("adreno: A640 CX trial: initial GDSCR=%#x HW_CTRL=%#x\n", s.gdscr, s.hw);
	if (!a640_cx_off(s)) {
		printf("adreno: A640 CX trial: initial state differs from donor; no request\n");
		goto done;
	}
	if (test == A640_CX_PARENT && !a640_parent_begin(&parent))
		goto done;
	printf("adreno: A640 CX trial: requesting CX on\n");
	if (!a640_cx_read(cfg, gdscr, &s) || !a640_cx_off(s)) {
		printf("adreno: A640 CX trial: state changed before request\n");
		goto done;
	}
	wr(gdscr, s.gdscr & ~A640_CX_SW_COLLAPSE);
	bool ack = a640_cx_wait(cfg, gdscr, true, &s);
	printf("adreno: A640 CX trial: on=%u GDSCR=%#x HW_CTRL=%#x\n", (unsigned)ack, s.gdscr, s.hw);

	if (ack && test == A640_CX_PARENT)
		a640_parent_held(&parent, cfg, gdscr);
	if (ack && test == A640_CX_ROOT)
		a640_gmu_clock_trial(cfg, gdscr);

	/* Even a timed-out ON transition may have latched our request. Always
	 * inspect its current value and preserve every other bit on release. */
	if (!a640_cx_read(cfg, gdscr, &s) || s.gdscr == ~0u || s.hw == ~0u ||
	    (s.gdscr & A640_CX_HW_CONTROL)) {
		printf("adreno: A640 CX trial: cannot establish software control for release\n");
		goto done;
	}
	if (!(s.gdscr & A640_CX_SW_COLLAPSE)) {
		printf("adreno: A640 CX trial: restoring SW_COLLAPSE\n");
		wr(gdscr, s.gdscr | A640_CX_SW_COLLAPSE);
	}
	restored = a640_cx_wait(cfg, gdscr, false, &s);
	printf("adreno: A640 CX trial: on=%u restored=%u GDSCR=%#x HW_CTRL=%#x\n",
	    (unsigned)ack, (unsigned)restored, s.gdscr, s.hw);
done:
	if (test == A640_CX_PARENT)
		a640_parent_end(&parent, restored);
	ml_io_unmap(mapped, size);
}

#endif
