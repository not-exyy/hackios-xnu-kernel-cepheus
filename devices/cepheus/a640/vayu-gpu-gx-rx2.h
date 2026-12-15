/* SPDX-License-Identifier: APSL-2.0
 * Legacy A640 GX startup, following the measured cepheus HFI/OOB sequence.
 * GX itself is controlled by the authenticated platform/GMU power path.
 */
enum {
	V640_GX_GDSCR = 0x02c9100c, V640_GX_STATUS = 0x02c7e340,
	V640_GX_RPMH_STATE = 0x02c7e3b0, V640_GX_RBBM_STATUS = 0x02c00840,
	V640_GX_RBBM_IRQ = 0x02c00804, V640_GPU_CX_BUSY_STATUS = 0x02c8ec30,
};
static const uint32_t v640_gx_oob_set = 1u << 30, v640_gx_oob_ack = 1u << 31;
#ifdef V640_ZAP_STAGING
#include "vayu-gpu-zap-rx2.h"
#endif

static bool
v640_gx_sample(struct v640_smmu_report *r, uint32_t cb, bool after)
{
	static const struct v640_boot_word status[] = {
		V640_BOOT_WORD(V640_GX_GDSCR, 0), V640_BOOT_WORD(V640_GX_STATUS, 0),
		V640_BOOT_WORD(V640_GX_RPMH_STATE, 0),
	};
	if (!v640_boot_sample(r, cb) || r->gmu_boot.fw != 0xbabefaceu || r->gmu_boot.cm3_reset ||
	    !v640_boot_read(r, status, V640_ARRAY_COUNT(status)))
		return false;
	const uint32_t gdscr = v640_worker.items[0].value, sptprac = v640_worker.items[1].value;
	if (after) {
		r->gpu_gx.gdscr_after = gdscr;
		r->gpu_gx.status_after = sptprac;
		r->gpu_gx.rpmh_after = v640_worker.items[2].value;
	} else {
		r->gpu_gx.gdscr_before = gdscr;
		r->gpu_gx.status_before = sptprac;
	}
	return gdscr != UINT32_MAX && sptprac != UINT32_MAX;
}

static bool
v640_gx_notify(struct v640_smmu_report *r, uint32_t address, uint32_t value)
{
	v640_worker.count = 0;
	v640_worker_store(address, value);
	return v640_domain_run(r);
}

#ifdef V640_CP_STAGING
#include "vayu-gpu-cp-rx2.h"
#endif

static bool
v640_gx_command(struct v640_smmu_report *r, uint32_t cb, struct v640_gmu_memory *m,
    const uint32_t *message, unsigned count, unsigned index)
{
	struct v640_hfi_reply reply = { 0 };
	const bool accepted = v640_boot_send(r, cb, m, message, count, &reply);
	r->gpu_gx.ack[index] = reply.ack;
	r->gpu_gx.echo[index] = reply.echo;
	r->gpu_gx.verdict[index] = reply.verdict;
	return accepted;
}

static void
v640_gx_trial(struct v640_smmu_report *r, uint32_t cb, struct v640_gmu_memory *m)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	static const uint32_t ecp[] = { 0x0030040b, 1, 0, 0 };
	static const uint32_t core_fw[] = { 0x0040020e, 0 };
	/* PERF table index 1 is the common cepheus 257 MHz OPP. Keep the
	 * firmware's existing BW index while selecting this performance row.
	 */
	static const uint32_t vote[] = { 0x0050041e, 1, 1, 0xff };
	static const uint32_t start[] = { 0x0060010a };
	static const uint32_t slumber[] = { 0x00700321, 0, 0 };
	static const struct v640_boot_word off[] = {
		V640_BOOT_WORD(V640_GX_GDSCR, 0), V640_BOOT_WORD(V640_GX_STATUS, 0),
		V640_BOOT_WORD(V640_GPU_CX_BUSY_STATUS, 0),
	};
	static const struct v640_boot_word rbbm[] = {
		V640_BOOT_WORD(V640_GX_RBBM_STATUS, 0), V640_BOOT_WORD(V640_GX_RBBM_IRQ, 0),
	};
	if (!v640_gx_sample(r, cb, false) || (r->gpu_gx.gdscr_before & (1u << 31)) ||
	    (r->gmu_boot.irq & v640_gx_oob_ack))
		return;
	r->gpu_gx.phase = 1;
	fb_reply("INFO", "configuring legacy ECP and core firmware");
	if (!v640_gx_command(r, cb, m, ecp, V640_ARRAY_COUNT(ecp), 0) ||
	    !v640_gx_command(r, cb, m, core_fw, V640_ARRAY_COUNT(core_fw), 1))
		return;
	r->gpu_gx.phase = 2;
	fb_reply("INFO", "requesting the 257 MHz GX performance level");
	if (!v640_gx_command(r, cb, m, vote, V640_ARRAY_COUNT(vote), 2))
		return;
	r->gpu_gx.phase = 3;

	fb_reply("INFO", "requesting and checking the GPU OOB power hold");
	r->gpu_gx.oob_sent = 1;
	if (!v640_gx_notify(r, V640_GMU_HFI_NOTIFY, v640_gx_oob_set))
		goto release;
	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0) / 2;
	do {
		if (!v640_gx_sample(r, cb, true))
			goto release;
		r->gpu_gx.oob_irq |= r->gmu_boot.irq & v640_gx_oob_ack;
		if (r->gpu_gx.oob_irq && !(r->gpu_gx.status_after & 0xc0) &&
		    (r->gpu_gx.gdscr_after & (1u << 31))) {
			r->gpu_gx.phase = 4;
			break;
		}
		v640_rx_delay(100);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);
	if (r->gpu_gx.phase != 4 || !v640_gx_notify(r, V640_GMU_HFI_CLEAR, v640_gx_oob_ack))
		goto release;

	fb_reply("INFO", "starting HFI graphics operation and reading GX");
	if (!v640_gx_command(r, cb, m, start, V640_ARRAY_COUNT(start), 3))
		goto release;
	r->gpu_gx.phase = 5;
	r->gpu_gx.hz = v640_measure(&io, 0x0b); /* GPUCC GX_GFX3D debug source */
	if (r->gpu_gx.hz < 247000000 || r->gpu_gx.hz > 267000000 ||
	    !v640_boot_read(r, rbbm, V640_ARRAY_COUNT(rbbm)))
		goto release;
	r->gpu_gx.rbbm = v640_worker.items[0].value;
	r->gpu_gx.rbbm_irq = v640_worker.items[1].value;
	if (r->gpu_gx.rbbm != UINT32_MAX && r->gpu_gx.rbbm_irq != UINT32_MAX) {
		r->gpu_gx.phase = 6;
#ifdef V640_ZAP_STAGING
		fb_reply("INFO", "checking stock cepheus ZAP through Qualcomm PAS");
#ifdef V640_CP_STAGING
		if (v640_zap_trial(r)) {
			fb_reply("INFO", "attaching graphics SMMU and testing SQE and CP");
			v640_cp_trial(r, cb);
		}
#else
		v640_zap_trial(r);
#endif
#endif
	}

release:
#ifdef V640_CP_STAGING
	if (r->gpu_cp.submitted != r->gpu_cp.completed)
		return;
#endif
	fb_reply("INFO", "releasing the GPU OOB hold before PSCI");
	if (r->worker_status != V640_WORKER_OK)
		return;
	r->gpu_gx.oob_release = v640_gx_notify(r, V640_GMU_HFI_NOTIFY, v640_gx_oob_ack);
	if (!r->gpu_gx.oob_release || r->gpu_gx.phase != 6)
		return;
	fb_reply("INFO", "requesting HFI PREPARE_SLUMBER");
	struct v640_hfi_reply reply = { 0 };
	const bool accepted = v640_boot_send(r, cb, m, slumber, V640_ARRAY_COUNT(slumber), &reply);
	r->gpu_gx.slumber_ack = reply.ack;
	r->gpu_gx.slumber_echo = reply.echo;
	r->gpu_gx.slumber_verdict = reply.verdict;
	if (!accepted)
		return;
	const uint64_t off_deadline = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0) / 10;
	r->gpu_gx.busy_after = UINT32_MAX;
	do {
		if (!v640_boot_sample(r, cb) || !v640_boot_read(r, off, V640_ARRAY_COUNT(off)))
			return;
		r->gpu_gx.gdscr_release = v640_worker.items[0].value;
		r->gpu_gx.status_release = v640_worker.items[1].value;
		r->gpu_gx.busy_after = v640_worker.items[2].value;
		if (!(r->gpu_gx.gdscr_release & (1u << 31)) && r->gpu_gx.status_release != UINT32_MAX &&
		    (r->gpu_gx.status_release & 0xc0) == 0xc0 && !(r->gpu_gx.busy_after & (1u << 23))) {
			r->gpu_gx.off_confirmed = 1;
			return;
		}
		v640_rx_delay(100);
	} while (READ_SYSREG(CNTVCT_EL0) < off_deadline);
}
