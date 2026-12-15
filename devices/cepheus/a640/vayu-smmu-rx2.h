/* SPDX-License-Identifier: APSL-2.0 */
#include "smmu.h"

/* Mi 9 KGSL provider resources from msm-arm-smmu-sm8150.dtsi.
 * Clock register addresses also appear in the APSL vayu driver.
 * Inventory only reads. The opt-in SMR and domain tests restore their own entries.
 * It follows the separate ID/mask checks in Xiaomi arm_smmu_test_smr_masks().
 */
enum {
	V640_KGSL_SMMU = 0x02ca0000,
	V640_KGSL_APERTURE = 0x10000,
	V640_KGSL_MAX_SLOTS = 255,
	V640_KGSL_MAX_BANKS = 8, /* at most eight 4 KiB banks in this aperture */
};
#include "vayu-smmu-worker-rx2.h"

static const uint32_t v640_smmu_clocks[] = {
	V640_GCC + 0x7100c, V640_GCC + 0x71018, V640_CC + 0x1078,
};

struct v640_smmu_report {
	uint32_t magic, bytes, stage, restored;
	uint32_t clocks_before[3], clocks_on[3], clocks_after[3];
	uint32_t ahb_hz;
	uint32_t id[3], id7, scr0, sfsr, sgfsynr1;
	uint32_t page_bytes, cb_base, groups, banks;
	struct { uint32_t smr, s2cr; } stream[V640_KGSL_MAX_SLOTS];
	struct { uint32_t cbar, cba2r; } bank[V640_KGSL_MAX_BANKS];
	uint32_t worker_status, worker_register;
	struct { uint32_t sctlr, fsr; } context[V640_KGSL_MAX_BANKS];
	struct { uint32_t state, before, sid_read, mask_read, after; } smr0;
	struct {
		uint32_t phase, rollback, sme, bank, asid, page_low, page_high;
		uint32_t smr_read, s2cr_read, sctlr_read, fsr_read, ttbr_low, ttbr_high;
		uint32_t failed_register, expected, observed;
		uint32_t match_removed, fault_route, context_restored, s2cr_detached, sctlr_detached;
	} domain;
#ifdef V640_GMU_STAGING
	struct {
		uint32_t phase, pages, table_crc, region_crc[5], ufs_before, ufs_while;
	} gmu_memory;
	struct {
		uint32_t phase, hz, reset, fw, hfi, fence, rscc, ao_moved;
		uint32_t changed, verified, restored, clock_restored, first_bad, expected, observed;
	} gmu_tcm;
	struct {
		uint32_t phase, mismatch_register, expected, observed, cmd_db, rails[4];
		uint32_t rscc_status, pdc_before, pdc_programmed, fw, hfi, version, irq, fsr, gfsr, cm3_reset, ao_irq;
		uint32_t request, ack, echo, verdict, msg_write, ddr_axi, reset_confirmed;
		uint32_t rscc_hidden[6];
	} gmu_boot;
	struct {
		uint32_t phase, request, ack, echo, verdict, msg_write, resources[4];
	} gmu_bw;
	struct {
		uint32_t phase, hz, gdscr_before, status_before, gdscr_after, status_after, rpmh_after;
		uint32_t oob_sent, oob_irq, oob_release, gdscr_release, status_release, off_confirmed;
		uint32_t rbbm, rbbm_irq, ack[4], echo[4], verdict[4];
		uint32_t slumber_ack, slumber_echo, slumber_verdict, busy_after;
	} gpu_gx;
#ifdef V640_ZAP_STAGING
	struct {
		uint32_t phase, worker, memory_type, metadata;
		uint32_t status[3], calls[3], answer_low[3], answer_high[3];
		uint32_t metadata_hi, map_bounds, affinity, alloc32, alloc36;
		uint32_t esr, far, elr, far_hi, elr_hi;
	} gpu_zap;
#endif
#ifdef V640_CP_STAGING
	struct {
		uint32_t phase, sqe, submitted, completed, init_rptr, zap_rptr, rptr, wptr;
		uint32_t status, irq, fault, cp_irq, protect, fsr, gmufsr, gfsr;
		uint32_t expected_fence, fence, marker;
	} gpu_cp;
#endif
#endif
};

static void
v640_smmu_read(struct v640_smmu_report *r)
{
	const uint32_t base = V640_KGSL_SMMU;
	fb_reply("INFO", "secondary CPU reading KGSL IDR0 at 02ca0020");
	v640_worker.count = 0;
	v640_worker_add(base + SMMU_IDR0);
	v640_worker_add(base + SMMU_IDR1);
	v640_worker_add(base + 0x28);
	v640_worker_add(base + 0x3c);
	r->worker_status = v640_worker_run(&r->worker_register);
	if (r->worker_status != V640_WORKER_OK)
		return;
	for (unsigned i = 0; i < 3; ++i)
		r->id[i] = v640_worker.items[i].value;
	r->id7 = v640_worker.items[3].value;
	r->stage = 3;
	if (!(r->id[0] & (1u << 30)) || !(r->id[0] & (1u << 27)) ||
	    r->id[0] == UINT32_MAX || r->id[1] == UINT32_MAX || r->id[2] == UINT32_MAX ||
	    ((r->id7 >> 4) & 0xf) != 2)
		return;

	r->page_bytes = r->id[1] >> 31 ? 0x10000 : 0x1000;
	r->cb_base = r->page_bytes << (1 + ((r->id[1] >> 28) & 7));
	r->groups = r->id[0] & 0xff;
	r->banks = r->id[1] & 0xff;
	if (!r->groups || !r->banks || r->banks > V640_KGSL_MAX_BANKS ||
	    r->cb_base + r->banks * r->page_bytes > V640_KGSL_APERTURE)
		return;

	fb_reply("INFO", "secondary CPU reading KGSL GR0 and GR1");
	v640_worker.count = 0;
	v640_worker_add(base + SMMU_SCR0);
	v640_worker_add(base + SMMU_SGFSR);
	v640_worker_add(base + SMMU_SGFSYNR1);
	for (unsigned i = 0; i < r->groups; ++i) {
		v640_worker_add(base + SMMU_SMR(i));
		v640_worker_add(base + SMMU_S2CR(i));
	}
	for (unsigned i = 0; i < r->banks; ++i) {
		v640_worker_add(base + r->page_bytes + SMMU_CBAR(i));
		v640_worker_add(base + r->page_bytes + SMMU_CBA2R(i));
	}
	r->worker_status = v640_worker_run(&r->worker_register);
	if (r->worker_status != V640_WORKER_OK)
		return;
	r->scr0 = v640_worker.items[0].value;
	r->sfsr = v640_worker.items[1].value;
	r->sgfsynr1 = v640_worker.items[2].value;
	unsigned item = 3;
	for (unsigned i = 0; i < r->groups; ++i) {
		r->stream[i].smr = v640_worker.items[item++].value;
		r->stream[i].s2cr = v640_worker.items[item++].value;
	}
	for (unsigned i = 0; i < r->banks; ++i) {
		r->bank[i].cbar = v640_worker.items[item++].value;
		r->bank[i].cba2r = v640_worker.items[item++].value;
	}
	r->stage = 4;

	fb_reply("INFO", "secondary CPU reading KGSL CB SCTLR and FSR");
	v640_worker.count = 0;
	for (unsigned i = 0; i < r->banks; ++i) {
		const uint32_t cb = base + r->cb_base + i * r->page_bytes;
		v640_worker_add(cb + SMMU_CB_SCTLR);
		v640_worker_add(cb + SMMU_CB_FSR);
	}
	r->worker_status = v640_worker_run(&r->worker_register);
	if (r->worker_status != V640_WORKER_OK)
		return;
	item = 0;
	for (unsigned i = 0; i < r->banks; ++i) {
		r->context[i].sctlr = v640_worker.items[item++].value;
		r->context[i].fsr = v640_worker.items[item++].value;
	}
	r->stage = 5;
}

enum v640_smmu_mode { V640_SMMU_CLOCKS, V640_SMMU_INVENTORY, V640_SMMU_SMR_MASKS, V640_SMMU_DOMAIN, V640_SMMU_GMU_MEMORY, V640_SMMU_GMU_TCM, V640_SMMU_GMU_BOOT, V640_SMMU_GMU_BW, V640_SMMU_GPU_GX };
enum v640_smr_state { V640_SMR_SKIPPED, V640_SMR_WRITABLE, V640_SMR_REFUSED, V640_SMR_CHANGED };

static bool
v640_smmu_test_smr0(struct v640_smmu_report *r)
{
	static struct v640_smmu_report after;
	const uint32_t smr0 = V640_KGSL_SMMU + SMMU_SMR(0);
	if (r->stage != 5 || r->groups != 6 || r->banks != 5 || r->scr0 != 0x2f0406 ||
	    r->sfsr || r->stream[0].smr || ((r->stream[0].s2cr >> 16) & 3) != 2 ||
	    (arc_mmio(V640_CX_GMU) & (V640_BIT_OFF | V640_BIT_ON)) != V640_BIT_OFF)
		return true;
	for (unsigned i = 0; i < r->groups; ++i) {
		if (r->stream[i].smr >> 31)
			return true;
	}
	for (unsigned i = 0; i < r->banks; ++i) {
		if ((r->context[i].sctlr & 1) || r->context[i].fsr)
			return true;
	}

	/* The idle RX2 command reserves this inactive SME for the test alone.
	 * The worker rechecks SMR0 immediately and never sets VALID.
	 */
	fb_reply("INFO", "temporarily testing the ID and mask fields of SMR0");
	v640_worker.count = 0;
	for (unsigned i = 0; i < 4; ++i) {
		v640_worker_add(smr0);
		v640_worker.items[i].value = 0;
	}
	v640_worker.test_smr0 = 1;
	r->worker_status = v640_worker_run(&r->worker_register);
	v640_worker.test_smr0 = 0;
	if (r->worker_status != V640_WORKER_OK)
		return r->worker_status != V640_WORKER_TIMEOUT;

	r->smr0.before = v640_worker.items[0].value;
	r->smr0.sid_read = v640_worker.items[1].value;
	r->smr0.mask_read = v640_worker.items[2].value;
	r->smr0.after = v640_worker.items[3].value;
	if (r->smr0.before || r->smr0.after) {
		r->smr0.state = V640_SMR_CHANGED;
		return false;
	}
	memset(&after, 0, sizeof(after));
	v640_smmu_read(&after);
	r->worker_status = after.worker_status;
	r->worker_register = after.worker_register;
	if (after.stage != 5 || after.scr0 != r->scr0 || after.sfsr != r->sfsr ||
	    after.sgfsynr1 != r->sgfsynr1 || after.groups != r->groups || after.banks != r->banks ||
	    memcmp(after.stream, r->stream, sizeof(r->stream)) ||
	    memcmp(after.bank, r->bank, sizeof(r->bank)) ||
	    memcmp(after.context, r->context, sizeof(r->context))) {
		r->smr0.state = V640_SMR_CHANGED;
		return false;
	}
	r->smr0.state = r->smr0.sid_read == 5 && r->smr0.mask_read == 0x04000000 ?
	    V640_SMR_WRITABLE : V640_SMR_REFUSED;
	return true;
}

#ifdef V640_GMU_STAGING
#include "vayu-gmu-stage-rx2.h"
#endif
#include "vayu-smmu-domain-rx2.h"

static void
v640_rx_smmu(enum v640_smmu_mode mode)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	static struct v640_smmu_report r;
	const uint32_t state = V640_BIT_OFF | V640_BIT_ON;
	const unsigned count = sizeof(v640_smmu_clocks) / sizeof(*v640_smmu_clocks);
	staged_data = NULL;
	staged_len = 0;
	if (!arc_lease_owner || !arc_fixture_ready() || !arc_lease_owner->lease ||
	    !str_eq(last_result, "idle") || READ_SYSREG(CNTVCT_EL0) >= arc_lease_deadline ||
	    (arc_mmio(V640_CFG_AHB) & state) != 1 ||
	    arc_mmio(V640_CX) != 0x222001 || arc_mmio(V640_CX_ACK) != 0x5ff4) {
		fb_reply("FAIL", "requires the GPU floor lease and idle GPU CX");
		return;
	}
	memset(&r, 0, sizeof(r));
	r.magic = 0x554d4d53; /* SMMU */
	r.bytes = sizeof(r);

	unsigned touched = 0;
	bool restored = true;
	r.stage = 1;
	fb_reply("INFO", "enabling GPU CX GDSC");
	v640_bits(&io, V640_CX, 1, 0);
	if (!v640_wait(&io, V640_CX_ACK, V640_BIT_OFF, V640_BIT_OFF) ||
	    (arc_mmio(V640_CX) & (V640_BIT_OFF | 3)) != V640_BIT_OFF)
		goto restore;
	fb_reply("INFO", "GPU CX acknowledged, reading SMMU clock CBCRs");
	for (unsigned i = 0; i < count; ++i) {
		r.clocks_before[i] = arc_mmio(v640_smmu_clocks[i]);
		if (r.clocks_before[i] == UINT32_MAX) goto restore;
	}
	static const char *const enable_message[] = {
		"enabling GCC GPU MEMNOC GFX", "enabling GCC GPU SNOC DVM GFX", "enabling GPU CC AHB",
	};
	for (unsigned i = 0; i < count; ++i) {
		++touched;
		fb_reply("INFO", enable_message[i]);
		v640_bits(&io, v640_smmu_clocks[i], V640_BIT_ON, V640_BIT_ON);
		const uint32_t mask = i == 2 ? V640_BIT_ON : state;
		if (!v640_wait(&io, v640_smmu_clocks[i], mask, V640_BIT_ON)) goto restore;
		r.clocks_on[i] = arc_mmio(v640_smmu_clocks[i]);
	}
	fb_reply("INFO", "GPU clock controls returned, measuring bus AHB");
	r.ahb_hz = v640_measure(&io, 0x10);
	if (r.ahb_hz < 1000000) goto restore;
	r.stage = 2;
	fb_reply("INFO", "calibrating secondary CPU on GCC GPU CFG AHB");
	v640_worker.count = 0;
	v640_worker_add(V640_CFG_AHB);
	r.worker_status = v640_worker_run(&r.worker_register);
	if (r.worker_status == V640_WORKER_TIMEOUT)
		goto export;
	if (r.worker_status == V640_WORKER_OK && (v640_worker.items[0].value & state) != 1)
		r.worker_status = V640_WORKER_MODE;
	if (mode != V640_SMMU_CLOCKS && r.worker_status == V640_WORKER_OK) {
		v640_smmu_read(&r);
		if (r.worker_status == V640_WORKER_TIMEOUT)
			goto export;
	}
	if (mode == V640_SMMU_SMR_MASKS && !v640_smmu_test_smr0(&r))
		goto export;
	if ((mode == V640_SMMU_DOMAIN || mode == V640_SMMU_GMU_MEMORY || mode == V640_SMMU_GMU_TCM || mode == V640_SMMU_GMU_BOOT || mode == V640_SMMU_GMU_BW || mode == V640_SMMU_GPU_GX) &&
	    !v640_smmu_domain_trial(&r, mode))
		goto export;

restore:
	fb_reply("INFO", "restoring SMMU clocks and GPU CX GDSC");
	while (touched) {
		unsigned i = --touched;
		v640_bits(&io, v640_smmu_clocks[i], V640_BIT_ON, r.clocks_before[i]);
		if (!v640_wait(&io, v640_smmu_clocks[i], state, r.clocks_before[i] & state))
			restored = false;
		r.clocks_after[i] = arc_mmio(v640_smmu_clocks[i]);
	}
	if (restored) {
		v640_bits(&io, V640_CX, 1, 1);
		r.restored = v640_wait(&io, V640_CX, UINT32_MAX, 0x222001) &&
		    v640_wait(&io, V640_CX_ACK, UINT32_MAX, 0x5ff4);
	}
export:
	if (!r.restored) {
		arc_broken = true;
		arc_reset_deadline = READ_SYSREG(CNTVCT_EL0) + 15 * READ_SYSREG(CNTFRQ_EL0);
	}
	print("vayu-smmu: stage=%d restored=%d ahb=%d id=%x/%x/%x/%x groups=%d banks=%d worker=%d register=%x\n",
	    (uint64_t)r.stage, (uint64_t)r.restored, (uint64_t)r.ahb_hz, (uint64_t)r.id[0], (uint64_t)r.id[1],
	    (uint64_t)r.id[2], (uint64_t)r.id7, (uint64_t)r.groups, (uint64_t)r.banks,
	    (uint64_t)r.worker_status, (uint64_t)r.worker_register);
	if (mode == V640_SMMU_SMR_MASKS)
		print("vayu-smmu: smr0 state=%d before=%x sid=%x mask=%x restored=%x\n",
		    (uint64_t)r.smr0.state, (uint64_t)r.smr0.before, (uint64_t)r.smr0.sid_read,
		    (uint64_t)r.smr0.mask_read, (uint64_t)r.smr0.after);
	if (mode == V640_SMMU_DOMAIN || mode == V640_SMMU_GMU_MEMORY || mode == V640_SMMU_GMU_TCM)
		print("vayu-smmu: domain phase=%d rollback=%d bank=%d sme=%d asid=%d failed=%x expected=%x observed=%x\n",
		    (uint64_t)r.domain.phase, (uint64_t)r.domain.rollback, (uint64_t)r.domain.bank,
		    (uint64_t)r.domain.sme, (uint64_t)r.domain.asid, (uint64_t)r.domain.failed_register,
		    (uint64_t)r.domain.expected, (uint64_t)r.domain.observed);
#ifdef V640_GMU_STAGING
	if (mode == V640_SMMU_GMU_TCM || mode == V640_SMMU_GMU_BOOT || mode == V640_SMMU_GMU_BW || mode == V640_SMMU_GPU_GX)
		print("vayu-gmu: tcm stage=%d hz=%d reset=%x fw=%x hfi=%x changed=%d written=%d restored=%d clock=%d\n",
		    (uint64_t)r.gmu_tcm.phase, (uint64_t)r.gmu_tcm.hz, (uint64_t)r.gmu_tcm.reset,
		    (uint64_t)r.gmu_tcm.fw, (uint64_t)r.gmu_tcm.hfi, (uint64_t)r.gmu_tcm.changed,
		    (uint64_t)r.gmu_tcm.verified, (uint64_t)r.gmu_tcm.restored, (uint64_t)r.gmu_tcm.clock_restored);
#endif
#ifdef V640_GMU_STAGING
	if (mode == V640_SMMU_GMU_BOOT || mode == V640_SMMU_GMU_BW || mode == V640_SMMU_GPU_GX)
		print("vayu-gmu: boot phase=%d fw=%x hfi=%x version=%x ack=%x echo=%x verdict=%x mismatch=%x reset=%d\n",
		    (uint64_t)r.gmu_boot.phase, (uint64_t)r.gmu_boot.fw, (uint64_t)r.gmu_boot.hfi,
		    (uint64_t)r.gmu_boot.version, (uint64_t)r.gmu_boot.ack, (uint64_t)r.gmu_boot.echo,
		    (uint64_t)r.gmu_boot.verdict, (uint64_t)r.gmu_boot.mismatch_register,
		    (uint64_t)r.gmu_boot.reset_confirmed);
	if (mode == V640_SMMU_GMU_BW || mode == V640_SMMU_GPU_GX)
		print("vayu-gmu: bw phase=%d request=%x ack=%x echo=%x verdict=%x rx=%d\n",
		    (uint64_t)r.gmu_bw.phase, (uint64_t)r.gmu_bw.request, (uint64_t)r.gmu_bw.ack,
		    (uint64_t)r.gmu_bw.echo, (uint64_t)r.gmu_bw.verdict, (uint64_t)r.gmu_bw.msg_write);
	if (mode == V640_SMMU_GPU_GX) {
		print("vayu-gx: stage=%d hz=%d gdscr=%x spt=%x oob=%x released=%d off=%d rbbm=%x\n",
		    (uint64_t)r.gpu_gx.phase, (uint64_t)r.gpu_gx.hz, (uint64_t)r.gpu_gx.gdscr_after,
		    (uint64_t)r.gpu_gx.status_after, (uint64_t)r.gpu_gx.oob_irq, (uint64_t)r.gpu_gx.oob_release,
		    (uint64_t)r.gpu_gx.off_confirmed, (uint64_t)r.gpu_gx.rbbm);
		print("vayu-gx: slumber ack=%x echo=%x verdict=%x cx_busy=%x gdscr=%x spt=%x\n",
		    (uint64_t)r.gpu_gx.slumber_ack, (uint64_t)r.gpu_gx.slumber_echo,
		    (uint64_t)r.gpu_gx.slumber_verdict, (uint64_t)r.gpu_gx.busy_after,
		    (uint64_t)r.gpu_gx.gdscr_release, (uint64_t)r.gpu_gx.status_release);
#ifdef V640_ZAP_STAGING
		print("vayu-zap: phase=%d worker=%d type=%d mdt=%x init=%x/%x memory=%x/%x auth=%x/%x\n",
		    (uint64_t)r.gpu_zap.phase, (uint64_t)r.gpu_zap.worker, (uint64_t)r.gpu_zap.memory_type,
		    (uint64_t)r.gpu_zap.metadata, (uint64_t)r.gpu_zap.status[0], (uint64_t)r.gpu_zap.answer_low[0],
		    (uint64_t)r.gpu_zap.status[1], (uint64_t)r.gpu_zap.answer_low[1],
		    (uint64_t)r.gpu_zap.status[2], (uint64_t)r.gpu_zap.answer_low[2]);
		print("vayu-zap: metadata high=%x map=%x affinity=%x alloc32=%x alloc36=%x\n",
		    (uint64_t)r.gpu_zap.metadata_hi, (uint64_t)r.gpu_zap.map_bounds, (uint64_t)r.gpu_zap.affinity,
		    (uint64_t)r.gpu_zap.alloc32, (uint64_t)r.gpu_zap.alloc36);
		print("vayu-zap: exception esr=%x far=%x elr=%x\n", (uint64_t)r.gpu_zap.esr,
		    (uint64_t)r.gpu_zap.far | (uint64_t)r.gpu_zap.far_hi << 32,
		    (uint64_t)r.gpu_zap.elr | (uint64_t)r.gpu_zap.elr_hi << 32);
#endif
#ifdef V640_CP_STAGING
		print("vayu-cp: phase=%d sqe=%x rptr=%d wptr=%d completed=%d fence=%x/%x readback=%x irq=%x fault=%x fsr=%x gfsr=%x\n",
		    (uint64_t)r.gpu_cp.phase, (uint64_t)r.gpu_cp.sqe, (uint64_t)r.gpu_cp.rptr,
		    (uint64_t)r.gpu_cp.wptr, (uint64_t)r.gpu_cp.completed, (uint64_t)r.gpu_cp.fence,
		    (uint64_t)r.gpu_cp.expected_fence, (uint64_t)r.gpu_cp.marker, (uint64_t)r.gpu_cp.irq,
		    (uint64_t)r.gpu_cp.fault, (uint64_t)r.gpu_cp.fsr, (uint64_t)r.gpu_cp.gfsr);
#endif
	}
#endif
	staged_data = (const char *)&r;
	staged_len = sizeof(r);
	fb_reply("OKAY", "staged KGSL SMMU inventory");
}
