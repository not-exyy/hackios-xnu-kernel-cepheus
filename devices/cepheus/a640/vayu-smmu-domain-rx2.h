/* SPDX-License-Identifier: APSL-2.0
 * Scoped stage-1 attach using SM8150's nonsecure KGSL register file.
 * The GMU clock stays off while installing and testing the translation tables.
 */
enum {
	V640_DOMAIN_SME = 1,
	V640_DOMAIN_S2CR_MASK = 0x030300ff,
	V640_DOMAIN_SCTLR_MASK = 0x1f7,
	V640_DOMAIN_SCTLR = 0x27,
};
static const uint32_t V640_DOMAIN_SMR = 0x84000005u; /* VALID, mask 0x400, SID 5 */

struct v640_domain_register {
	uint32_t address, saved, target, mask;
};

static bool
v640_domain_run(struct v640_smmu_report *r)
{
	r->worker_status = v640_worker_run(&r->worker_register);
	return r->worker_status == V640_WORKER_OK;
}

static bool
v640_domain_capture(struct v640_smmu_report *r, struct v640_domain_register *regs, unsigned n)
{
	v640_worker.count = 0;
	for (unsigned i = 0; i < n; ++i)
		v640_worker_add(regs[i].address);
	if (!v640_domain_run(r))
		return false;
	for (unsigned i = 0; i < n; ++i)
		regs[i].saved = v640_worker.items[i].value;
	return true;
}

static bool
v640_domain_apply(struct v640_smmu_report *r, const struct v640_domain_register *regs, unsigned n, bool restoring)
{
	v640_worker.count = 0;
	/* Restore the context words before restoring the global format selection. */
	for (unsigned i = 0; i < n; ++i) {
		const struct v640_domain_register *reg = &regs[restoring ? n - 1 - i : i];
		v640_worker_store(reg->address, restoring ? reg->saved & reg->mask : reg->target);
	}
	for (unsigned i = 0; i < n; ++i)
		v640_worker_add(regs[i].address);
	if (!v640_domain_run(r))
		return false;
	for (unsigned i = 0; i < n; ++i) {
		uint32_t expected = restoring ? regs[i].saved : regs[i].target;
		if ((v640_worker.items[n + i].value ^ expected) & regs[i].mask) {
			r->domain.failed_register = regs[i].address;
			r->domain.expected = expected;
			r->domain.observed = v640_worker.items[n + i].value;
			return false;
		}
	}
	return true;
}

static bool
v640_domain_invalidate(struct v640_smmu_report *r, uint32_t cb, unsigned asid)
{
	/* Only the reserved stage-1 ASID and context bank. */
	v640_worker.count = 0;
	v640_worker_store(cb + SMMU_CB_TLBIASID, asid);
	v640_worker_store(cb + SMMU_CB_TLBSYNC, 0);
	if (!v640_domain_run(r))
		return false;
	for (unsigned i = 0; i < 20; ++i) {
		v640_worker.count = 0;
		v640_worker_add(cb + SMMU_CB_TLBSTATUS);
		if (!v640_domain_run(r))
			return false;
		if (!(v640_worker.items[0].value & 1))
			return true;
	}
	r->domain.failed_register = cb + SMMU_CB_TLBSTATUS;
	r->domain.expected = 0;
	r->domain.observed = v640_worker.items[0].value;
	return false;
}

static bool
v640_domain_fingerprint(struct v640_smmu_report *r, unsigned bank, bool installed)
{
	static struct v640_smmu_report check;
	memset(&check, 0, sizeof(check));
	v640_smmu_read(&check);
	r->worker_status = check.worker_status;
	r->worker_register = check.worker_register;
	if (check.stage != 5 || check.scr0 != r->scr0 || check.sfsr != r->sfsr ||
	    check.sgfsynr1 != r->sgfsynr1 || check.groups != r->groups || check.banks != r->banks ||
	    memcmp(check.id, r->id, sizeof(r->id)) || check.cb_base != r->cb_base)
		return false;
	if (installed) {
		const unsigned sme = V640_DOMAIN_SME;
		r->domain.smr_read = check.stream[sme].smr;
		r->domain.s2cr_read = check.stream[sme].s2cr;
		r->domain.sctlr_read = check.context[bank].sctlr;
		r->domain.fsr_read = check.context[bank].fsr;
		if (r->domain.smr_read != V640_DOMAIN_SMR ||
		    (r->domain.s2cr_read & V640_DOMAIN_S2CR_MASK) != bank ||
		    (r->domain.sctlr_read & V640_DOMAIN_SCTLR_MASK) != V640_DOMAIN_SCTLR ||
		    (r->domain.fsr_read & SMMU_FSR_ALL))
			return false;
		check.stream[sme] = r->stream[sme];
		check.bank[bank] = r->bank[bank];
		check.context[bank] = r->context[bank];
	}
	return !memcmp(check.stream, r->stream, sizeof(r->stream)) &&
	    !memcmp(check.bank, r->bank, sizeof(r->bank)) &&
	    !memcmp(check.context, r->context, sizeof(r->context));
}

#ifdef V640_GMU_STAGING
#include "vayu-gmu-tcm-rx2.h"
#endif

static bool
v640_smmu_domain_trial(struct v640_smmu_report *r, enum v640_smmu_mode mode)
{
	const bool mapped = mode != V640_SMMU_DOMAIN;
	if (r->stage != 5 || r->id[0] != 0x4c017e06 || r->id[1] != 0x20000005 ||
	    r->scr0 != 0x2f0406 || r->sfsr || r->stream[V640_DOMAIN_SME].smr ||
	    ((r->stream[V640_DOMAIN_SME].s2cr >> 16) & 3) != 2 ||
	    (arc_mmio(V640_CX_GMU) & (V640_BIT_OFF | V640_BIT_ON)) != V640_BIT_OFF)
		return true;

	/* Import existing claims before reserving a context in the native RX2 owner.
	 * The trial requires a quiescent stream table. CB0 is left for graphics.
	 */
	for (unsigned i = 0; i < r->groups; ++i) {
		if (r->stream[i].smr >> 31)
			return true;
	}
	unsigned bank;
	for (bank = 1; bank < r->banks; ++bank) {
		if (!r->bank[bank].cbar && !r->bank[bank].cba2r &&
		    !(r->context[bank].sctlr & 1) && !r->context[bank].fsr)
			break;
	}
	if (bank == r->banks)
		return true;

	const unsigned asid = bank + 1; /* non-dynamic QCOM stage-1 allocation */
	const uint32_t gr1 = V640_KGSL_SMMU + r->page_bytes;
	const uint32_t cb = V640_KGSL_SMMU + r->cb_base + bank * r->page_bytes;
#ifdef V640_GMU_STAGING
	const unsigned pages = mapped ? sizeof(struct v640_gmu_memory) / 4096 : 1;
#else
	if (mapped)
		return true;
	const unsigned pages = 1;
#endif
	const uint64_t limit = (1ULL << 36) - 1;
	uint64_t page = limit;
	if (EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, pages, &page)))
		return true;
	if (!page || (page & 4095) || page > limit - (4096ULL * pages - 1))
		return !EFI_ERROR(BS->free_pages(page, pages));

#ifdef V640_GMU_STAGING
	if (mapped && !v640_gmu_prepare_memory(r, page))
		return !EFI_ERROR(BS->free_pages(page, pages));
#endif
	if (!mapped) {
		memset((void *)(uintptr_t)page, 0, 4096);
		clean_dcache(page, page + 4096);
	}
	const uint64_t ttbr = page | (uint64_t)asid << 48;
	r->domain.phase = 1;
	r->domain.sme = V640_DOMAIN_SME;
	r->domain.bank = bank;
	r->domain.asid = asid;
	r->domain.page_low = (uint32_t)page;
	r->domain.page_high = (uint32_t)(page >> 32);

	struct v640_domain_register config[] = {
		{ gr1 + SMMU_CBA2R(bank), 0, SMMU_CBA2R_64_BIT, 1 },
		{ gr1 + SMMU_CBAR(bank), 0, SMMU_CBAR_STAGE_1, 0x0003f3ff },
		{ cb + SMMU_CB_TCR2, 0, SMMU_TCR2, 0x0003801f },
		{ cb + SMMU_CB_TCR, 0, SMMU_TCR_39_BITS, 0x80ffffff },
		{ cb + SMMU_CB_TTBR0, 0, (uint32_t)ttbr, UINT32_MAX },
		{ cb + SMMU_CB_TTBR0 + 4, 0, (uint32_t)(ttbr >> 32), UINT32_MAX },
		{ cb + SMMU_CB_TTBR1, 0, 0, UINT32_MAX },
		{ cb + SMMU_CB_TTBR1 + 4, 0, 0, UINT32_MAX },
		{ cb + SMMU_CB_MAIR0, 0, SMMU_MAIR0, UINT32_MAX },
		{ cb + SMMU_CB_MAIR1, 0, 0, UINT32_MAX },
	};
	const unsigned n = sizeof(config) / sizeof(config[0]);
	struct v640_domain_register control = {
		cb + SMMU_CB_SCTLR, r->context[bank].sctlr, V640_DOMAIN_SCTLR, V640_DOMAIN_SCTLR_MASK,
	};
	struct v640_domain_register route = {
		V640_KGSL_SMMU + SMMU_S2CR(V640_DOMAIN_SME), r->stream[V640_DOMAIN_SME].s2cr,
		bank, V640_DOMAIN_S2CR_MASK,
	};
	struct v640_domain_register match = {
		V640_KGSL_SMMU + SMMU_SMR(V640_DOMAIN_SME), 0, V640_DOMAIN_SMR, UINT32_MAX,
	};
	bool control_touched = false, route_touched = false, match_touched = false;
	unsigned config_touched = 0;
	fb_reply("INFO", "reserving an idle bank and capturing its registers");
	if (!v640_domain_capture(r, config, n) || !v640_domain_fingerprint(r, bank, false))
		goto finish;
	r->domain.phase = 2;

	fb_reply("INFO", "selecting the AArch64 stage-1 bank format");
	config_touched = 2;
	if (!v640_domain_apply(r, config, config_touched, false))
		goto rollback;

	fb_reply("INFO", "installing the stage-1 tables");
	config_touched = n;
	if (!v640_domain_apply(r, config + 2, n - 2, false) || !v640_domain_invalidate(r, cb, asid))
		goto rollback;
	control_touched = true;
	if (!v640_domain_apply(r, &control, 1, false))
		goto rollback;
	r->domain.phase = 3;

	fb_reply("INFO", "publishing the kernel GMU stream with its clock off");
	route_touched = true;
	if (!v640_domain_apply(r, &route, 1, false))
		goto rollback;
	match_touched = true;
	if (!v640_domain_apply(r, &match, 1, false) || !v640_domain_fingerprint(r, bank, true))
		goto rollback;
	v640_worker.count = 0;
	v640_worker_add(cb + SMMU_CB_TTBR0);
	v640_worker_add(cb + SMMU_CB_TTBR0 + 4);
	if (!v640_domain_run(r))
		goto rollback;
	r->domain.ttbr_low = v640_worker.items[0].value;
	r->domain.ttbr_high = v640_worker.items[1].value;
	if ((r->domain.ttbr_low | (uint64_t)r->domain.ttbr_high << 32) != ttbr)
		goto rollback;
	r->domain.phase = 4;

#ifdef V640_GMU_STAGING
	if (mapped) {
		fb_reply("INFO", "reading prepared pages and UFS with the GMU domain attached");
		if (v640_gmu_inspect_memory(r, page) && mode != V640_SMMU_GMU_MEMORY &&
		    !v640_gmu_tcm_trial(r, mode, page, cb))
			return false;
	}
#endif

rollback:
	fb_reply("INFO", "detaching SID 5 and restoring the context");
	if (r->worker_status == V640_WORKER_TIMEOUT ||
	    (match_touched && !v640_domain_apply(r, &match, 1, true)))
		return false;
	r->domain.match_removed = 1;

	bool route_restored = !route_touched || v640_domain_apply(r, &route, 1, true);
	if (r->worker_status == V640_WORKER_TIMEOUT)
		return false;
	if (!route_restored) {
		/* Qualcomm's disabled route uses FAULT with no context selector.
		 * Unlike the raw boot snapshot it contains no inactive CB index.
		 */
		fb_reply("INFO", "restoring the disabled FAULT route");
		const struct v640_domain_register fault = { route.address, 0, 2u << 16, 3u << 16 };
		r->domain.fault_route = v640_domain_apply(r, &fault, 1, false);
		if (r->worker_status == V640_WORKER_TIMEOUT)
			return false;
	}

	/* SMR.VALID was confirmed clear. Disable this context even if firmware
	 * refused to restore the unassociated S2CR word.
	 */
	if ((control_touched && (!v640_domain_apply(r, &control, 1, true) ||
	    !v640_domain_invalidate(r, cb, asid))) || !v640_domain_apply(r, config, config_touched, true))
		return false;
	r->domain.context_restored = 1;
	v640_worker.count = 0;
	v640_worker_add(route.address);
	v640_worker_add(control.address);
	if (!v640_domain_run(r))
		return false;
	r->domain.s2cr_detached = v640_worker.items[0].value;
	r->domain.sctlr_detached = v640_worker.items[1].value;
	if (!v640_domain_fingerprint(r, bank, false))
		return false;
	r->domain.rollback = 1;
finish:
	if (r->worker_status == V640_WORKER_TIMEOUT)
		return false;
	return !EFI_ERROR(BS->free_pages(page, pages));
}
