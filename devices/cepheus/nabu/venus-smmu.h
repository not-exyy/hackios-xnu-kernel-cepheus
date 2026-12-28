/* Mi 9 apps SMMU. Include in camera.c after venus-uc.h. Keep the nonsecure
 * queue map separate from the optional CP_NON_PIXEL context. The caller owns the VPU, its power, a stable
 * zero-initialized token and both wired allocations. "quiesced" means DMA
 * has been excluded by the owner (including completion of pending requests).
 * Keep both allocations and the power votes while generation is nonzero,
 * even after a failed attach/detach. No PAS calls under darwin_smmu_lock. */
#ifndef CEPHEUS_VENUS_SMMU_H
#define CEPHEUS_VENUS_SMMU_H

struct venus_smmu_token {
	uint64_t generation;
	uint32_t slot, bank;
};

enum {
	VS_SLOTS = 94, VS_BANKS = 56, VS_SID = 0x2300, VS_MASK = 0x60
};

enum {
	VS_SCTLR, VS_CBA2R, VS_CBAR, VS_TCR2, VS_TCR, VS_TTBR0L, VS_TTBR0H,
	VS_TTBR1L, VS_TTBR1H, VS_MAIR0, VS_MAIR1, VS_S2CR, VS_SMR, VS_COUNT
};

struct venus_smmu_reg {
	vm_offset_t address;
	uint32_t saved, live;
};

struct venus_smmu_map {
	struct venus_smmu_token id;
	uint32_t sid;
	const struct venus_smmu_token *owner;
	struct venus_smmu_reg regs[VS_COUNT];
	vm_offset_t global, cb;
	bool active, sync_needed, parked;
};
static struct venus_smmu_map venus_map = { .sid = VS_SID };
static struct venus_smmu_map venus_np = { .sid = 0x2304 };

/* Like board/mmio.h DARWIN_MMIO_EXACT, avoid a store from WZR on trapped
 * SMMU accesses. Keep the camera's ordinary MMIO helpers unchanged. */
static uint32_t __attribute__((noinline))
venus_smmu_read(vm_offset_t address)
{
#if defined(__arm64__) && !defined(DARWIN_MMIO_TEST)
	uint32_t value;
	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
#else
	return rd(address);
#endif
}

static void __attribute__((noinline))
venus_smmu_write(vm_offset_t address, uint32_t value)
{
#if defined(__arm64__) && !defined(DARWIN_MMIO_TEST)
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
#else
	wr(address, value);
#endif
	darwin_barrier();
}

static bool
venus_smmu_layout(void)
{
	/* Layout measured on cepheus. No extended IDs, no unmatched bypass.
	 * Never change global controls or global fault state. */
	return !fake && cepheus_camera() && smmu && SMMU_PHYS == 0x15000000 &&
	    (venus_smmu_read(smmu + SMMU_SCR0) & 0x409) == 0x400 &&
	    venus_smmu_read(smmu + SMMU_IDR0) == 0x4c017e5e &&
	    venus_smmu_read(smmu + SMMU_IDR1) == 0x60000038;
}

/* CB_FSR[10:9] is FORMAT, not an error. On the Mi 9 the configured
 * bank reports 0x400 even before a stream is published. Only test and
 * clear fault bits, exactly as board/camera.c and ARM_SMMU_CB_FSR_FAULT
 * in drivers/iommu/arm/arm-smmu/arm-smmu.h do. */
static uint32_t
venus_smmu_faults(vm_offset_t cb)
{
	return venus_smmu_read(cb + SMMU_CB_FSR) & SMMU_FSR_ALL;
}

static bool
venus_smmu_scan(struct venus_smmu_map *m, bool find)
{
	uint64_t used = 0;
	uint32_t slot = VS_SLOTS, fallback = VS_SLOTS;
	for (uint32_t n = 0; n < VS_SLOTS; n++) {
		if (!find && n == m->id.slot) continue;
		uint32_t match = venus_smmu_read(smmu + SMMU_SMR(n));
		if (!(match >> 31)) {
			/* Prefer an unused ordinary translation entry to a FAULT
			 * sentinel. Some Qualcomm firmware ignores FAULT writes. */
			if (find && slot == VS_SLOTS) {
				uint32_t route = venus_smmu_read(smmu + SMMU_S2CR(n));
				if (route < VS_BANKS) slot = n;
				else if (fallback == VS_SLOTS && route == 0x200ffu) fallback = n;
			}
			continue;
		}
		if (!(((match & 0x7fff) ^ m->sid) & ~((match >> 16 & 0x7fff) | VS_MASK))) return false;
		uint32_t bank = venus_smmu_read(smmu + SMMU_S2CR(n)) & 255;
		if (bank < VS_BANKS) used |= 1ull << bank;
	}
	if (!find) return !(used & (1ull << m->id.bank));
	if (slot == VS_SLOTS) slot = fallback;
	if (slot == VS_SLOTS) return false;
	uint32_t b = 0;
	while (b < VS_BANKS && (used & (1ull << b))) b++;
	if (b == VS_BANKS) return false;

	/* Use the same first unreferenced bank as camera.c. Do not probe a
	 * series of unrelated contexts when the candidate is unavailable. */
	static vm_offset_t attrs, banks[VS_BANKS];
	if (!attrs) attrs = ml_io_map(SMMU_PHYS + 0x1000, 0x1000);
	if (!banks[b]) banks[b] = ml_io_map(SMMU_PHYS + 0x80000 + b * 0x1000, 0x1000);
	vm_offset_t cb = banks[b];
	if (!attrs || !cb || (venus_smmu_read(cb + SMMU_CB_SCTLR) & 1) ||
	    venus_smmu_faults(cb) || (venus_smmu_read(cb + SMMU_CB_TLBSTATUS) & 1)) return false;
	vm_offset_t addresses[VS_COUNT] = {
		cb + SMMU_CB_SCTLR, attrs + SMMU_CBA2R(b), attrs + SMMU_CBAR(b),
		cb + SMMU_CB_TCR2, cb + SMMU_CB_TCR, cb + SMMU_CB_TTBR0, cb + SMMU_CB_TTBR0 + 4,
		cb + SMMU_CB_TTBR1, cb + SMMU_CB_TTBR1 + 4, cb + SMMU_CB_MAIR0, cb + SMMU_CB_MAIR1,
		smmu + SMMU_S2CR(slot), smmu + SMMU_SMR(slot)
	};
	for (unsigned i = 0; i < VS_COUNT; i++) {
		uint32_t old = venus_smmu_read(addresses[i]);
		m->regs[i] = (struct venus_smmu_reg){addresses[i], old, old};
	}
	m->id.slot = slot;
	m->id.bank = b;
	m->global = smmu;
	m->cb = cb;
	return !(m->regs[VS_SMR].saved >> 31) && !(m->regs[VS_SCTLR].saved & 1);
}

static bool
venus_smmu_put(struct venus_smmu_map *m, unsigned index, uint32_t value, uint32_t mask)
{
	struct venus_smmu_reg *r = &m->regs[index];
	venus_smmu_write(r->address, value);
	uint32_t got = venus_smmu_read(r->address);
	if (!((got ^ value) & mask)) {
		r->live = got;
		return true;
	}
	/* A dropped write leaves the previous value. If we see a third
	 * value, keep the old expectation so rollback refuses to overwrite
	 * an unrecognized owner, even on the first failed readback. */
	say("venus-smmu: reg=%u want=%#x got=%#x\n", index, value, got);
	return false;
}

static bool
venus_smmu_sync(struct venus_smmu_map *m)
{
	vm_offset_t cb = m->cb;
	m->sync_needed = true;
	if (venus_smmu_read(cb + SMMU_CB_TLBSTATUS) & 1) return false;
	venus_smmu_write(cb + SMMU_CB_TLBIASID, m->id.bank);
	venus_smmu_write(cb + SMMU_CB_TLBSYNC, 1);
	for (unsigned wait = 0; wait <= 1000; wait++) {
		if (!(venus_smmu_read(cb + SMMU_CB_TLBSTATUS) & 1)) {
			darwin_barrier();
			m->sync_needed = false;
			return true;
		}
		spin_us(10);
	}
	return false;
}

static bool
venus_smmu_owned(struct venus_smmu_map *m, const struct venus_smmu_token *t)
{
	if (!t || m->owner != t || !t->generation || t->generation != m->id.generation ||
	    t->bank != m->id.bank || t->slot != m->id.slot ||
	    smmu != m->global || !venus_smmu_layout() || !venus_smmu_scan(m, false)) return false;
	for (unsigned i = 0; i < VS_COUNT; i++) {
		struct venus_smmu_reg *r = &m->regs[i];
		uint32_t got = venus_smmu_read(r->address);
		if (got != r->live) {
			say("venus-smmu: changed reg=%u live=%#x got=%#x\n", i, r->live, got);
			return false;
		}
	}
	return true;
}

static bool
venus_smmu_healthy(struct venus_smmu_map *m)
{
	uint32_t fsr = venus_smmu_faults(m->cb);
	uint32_t global = venus_smmu_read(smmu + SMMU_SGFSR);
	uint32_t tlb = venus_smmu_read(m->cb + SMMU_CB_TLBSTATUS);
	if (!fsr && !global && !(tlb & 1)) return true;
	say("venus-smmu: fsr=%#x global=%#x stream=%#x tlb=%#x smr=%#x\n", fsr, global,
	    venus_smmu_read(smmu + SMMU_SGFSYNR1), tlb, m->regs[VS_SMR].live);
	return false;
}

/* power3, Mi 9: the initial CBAR=0 view cannot be selected again.
 * Never reinterpret its stale SCTLR or table addresses as Stage 1 state.
 * If firmware keeps the exact Stage 1 configuration installed by us, the
 * sole alternate release state is a disabled, unreferenced bank with no
 * table bases. A changed value, even another disabled mode, is not ours. */
static bool
venus_smmu_empty(struct venus_smmu_map *m, const struct venus_smmu_token *t)
{
	struct venus_smmu_reg *r = m->regs;
	if (!venus_smmu_owned(m, t) || (r[VS_SMR].live >> 31) || r[VS_SCTLR].live ||
	    r[VS_CBAR].saved || r[VS_CBAR].live != SMMU_CBAR_STAGE_1 ||
	    r[VS_CBA2R].live != SMMU_CBA2R_64_BIT || m->sync_needed ||
	    (venus_smmu_read(m->cb + SMMU_CB_TLBSTATUS) & 1) ||
	    venus_smmu_faults(m->cb)) return false;
	for (unsigned i = VS_TTBR0L; i <= VS_TTBR1H; i++)
		if (r[i].live) return false;
	return true;
}

static bool
venus_smmu_restore(struct venus_smmu_map *m, struct venus_smmu_token *t)
{
	/* Called with lock and a quiesced master. A stale token or any
	 * external reconfiguration forbids even a speculative undo. */
	if (!venus_smmu_owned(m, t)) return false;
	m->active = false;
	/* A stalled request contradicts the caller's quiescence report. */
	if (venus_smmu_faults(m->cb) & (1u << 30)) return false;
	struct venus_smmu_reg *r = m->regs;
	if (r[VS_SMR].live != r[VS_SMR].saved &&
	    !venus_smmu_put(m, VS_SMR, r[VS_SMR].saved, ~0u)) return false;
	/* Nothing matches this slot now. Retire the context and its TTBRs
	 * before touching the unused route so a failed S2CR restore cannot
	 * leave a live, unreferenced bank blocking the next camera client. */
	if ((r[VS_SCTLR].live & 1) && !venus_smmu_put(m, VS_SCTLR, 0, ~0u)) return false;
	if (m->sync_needed && !venus_smmu_sync(m)) return false;
	uint32_t fsr = venus_smmu_faults(m->cb);
	if (fsr) {
		say("venus-smmu: bank=%u fsr=%#x far=%#x syndrome=%#x\n", t->bank, fsr,
		    venus_smmu_read(m->cb + SMMU_CB_FAR), venus_smmu_read(m->cb + SMMU_CB_FSYNR0));
		/* Do not resume a stalled transaction or touch another bank. */
		if (fsr & (1u << 30)) return false;
		venus_smmu_write(m->cb + SMMU_CB_FSR, fsr);
		if (venus_smmu_faults(m->cb)) return false;
	}
	if (!m->parked && !r[VS_CBAR].saved &&
	    r[VS_CBAR].live == SMMU_CBAR_STAGE_1 && r[VS_CBA2R].live == SMMU_CBA2R_64_BIT) {
		if (r[VS_SCTLR].live || (r[VS_SMR].live >> 31) || !venus_smmu_owned(m, t)) return false;
		for (unsigned i = VS_TTBR0L; i <= VS_TTBR1H; i++)
			if (r[i].live && !venus_smmu_put(m, i, 0, ~0u)) return false;
		/* Keep the 64-bit view until both halves of both TTBRs read zero.
		 * Sync again after clearing the roots, including partial setup. */
		if (!venus_smmu_sync(m) || !venus_smmu_empty(m, t)) return false;
		if (!venus_smmu_put(m, VS_CBAR, 0, ~0u)) {
			if (!venus_smmu_empty(m, t)) return false;
			m->parked = true;
		}
	}
	for (unsigned n = m->parked ? 0 : VS_S2CR; n; n--) {
		unsigned i = n - 1;
		if (r[i].live != r[i].saved && !venus_smmu_put(m, i, r[i].saved, ~0u)) return false;
	}
	if (!venus_smmu_owned(m, t)) return false;
	struct venus_smmu_reg *route = &r[VS_S2CR];
	if (route->live != route->saved && !venus_smmu_put(m, VS_S2CR, route->saved, ~0u)) {
		/* Linux drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c,
		 * qcom_smmu_write_s2cr. On affected firmware FAULT writes
		 * disappear, while the 0x100ff encoding stores FAULT/0xff.
		 * Never issue it for a live SMR. Require the exact old value
		 * on readback. A different value never counts as restored. */
		if (route->saved != 0x200ffu || route->live != t->bank ||
		    (r[VS_SMR].live >> 31) || (r[VS_SCTLR].live & 1) ||
		    !venus_smmu_owned(m, t)) return false;
		venus_smmu_write(route->address, route->saved);
		uint32_t got = venus_smmu_read(route->address);
		if (got == route->live && venus_smmu_owned(m, t)) {
			venus_smmu_write(route->address, 0x100ffu);
			got = venus_smmu_read(route->address);
			say("venus-smmu: qcom fault restore slot=%u read=%#x\n", t->slot, got);
			if (got == 0x100ffu) {
				/* Not the Qualcomm quirk. Restore the original FAULT
				 * encoding immediately while the slot is invalid. */
				venus_smmu_write(route->address, route->saved);
				got = venus_smmu_read(route->address);
			}
		}
		if (got != route->saved) return false;
		route->live = got;
	}
	if (!venus_smmu_owned(m, t)) return false;
	if (m->parked) {
		if (route->live != route->saved || !venus_smmu_empty(m, t)) return false;
		say("venus-smmu: bank=%u parked=1 exact_restore=0 cbar=%#x->%#x cba2r=%#x->%#x "
		    "sctlr=%#x->%#x ttbr0=0 ttbr1=0 tlb_synced=1 unmatched=1 s2cr=%#x\n",
		    t->bank, r[VS_CBAR].saved, r[VS_CBAR].live, r[VS_CBA2R].saved, r[VS_CBA2R].live,
		    r[VS_SCTLR].saved, r[VS_SCTLR].live, route->live);
	}
	m->owner = NULL;
	*t = (struct venus_smmu_token){0};
	return true;
}

static uint64_t
venus_smmu_pa(uintptr_t va)
{
	return kvtophys((vm_offset_t)va);
}

/* Both roots have been built in separate, validated wired allocations.
 * The caller holds darwin_smmu_lock. No table is modified here. */
static bool
venus_smmu_install(struct venus_smmu_map *m, struct venus_smmu_token *t, uint64_t root)
{
	static uint64_t serial;
	if (!t || m->owner || t->generation || serial == UINT64_MAX ||
	    !venus_smmu_layout() || venus_smmu_read(smmu + SMMU_SGFSR)) return false;
	if (!venus_uc_pa_valid(root) || !venus_smmu_scan(m, true)) return false;
	m->parked = false;
	m->id.generation = ++serial;
	m->owner = t;
	*t = m->id;
	say("venus-smmu: slot=%u bank=%u old_smr=%#x old_s2cr=%#x old_sctlr=%#x\n",
	    t->slot, t->bank, m->regs[VS_SMR].saved, m->regs[VS_S2CR].saved,
	    m->regs[VS_SCTLR].saved);
	root |= (uint64_t)t->bank << 48;
	uint32_t setup[VS_S2CR] = {0, SMMU_CBA2R_64_BIT, SMMU_CBAR_STAGE_1,
	    SMMU_TCR2, SMMU_TCR_39_BITS, (uint32_t)root, (uint32_t)(root >> 32),
	    0, 0, SMMU_MAIR0, 0};
	for (unsigned i = 0; i < VS_S2CR; i++) {
		/* Hardware can hardwire reserved fields. Check TCR2.PASIZE,
		 * AS, CBAR.TYPE and CBA2R.VA64, then pin actual readbacks. */
		uint32_t mask = i == VS_TCR2 ? 0x17u : i == VS_CBAR ? 0x30000u : i == VS_CBA2R ? 1u : ~0u;
		if (!venus_smmu_put(m, i, setup[i], mask)) goto undo;
	}
	if (!venus_smmu_sync(m)) goto undo;
	m->sync_needed = true;
	/* On cepheus writing SCTLR=0x1127 reads back 0x127. */
	if (!venus_smmu_put(m, VS_SCTLR, SMMU_SCTLR_ON, ~0x1000u) ||
	    !venus_smmu_put(m, VS_S2CR, t->bank, ~0u) ||
	    !venus_smmu_owned(m, t) || !venus_smmu_healthy(m) ||
	    !venus_smmu_put(m, VS_SMR, (1u << 31) | VS_MASK << 16 | m->sid, ~0u) ||
	    !venus_smmu_owned(m, t) || !venus_smmu_healthy(m)) goto undo;
	m->active = true;
	return true;
undo:
	say("venus-smmu: attach failed smr=%#x s2cr=%#x ctrl=%#x\n",
	    m->regs[VS_SMR].live, m->regs[VS_S2CR].live,
	    m->regs[VS_SCTLR].live);
	if (!venus_smmu_restore(m, t)) say("venus-smmu: rollback pending, keep DMA memory wired\n");
	return false;
}

static bool
venus_smmu_attach(struct venus_smmu_token *t, uint64_t *table, uint8_t *uc, bool quiesced)
{
	bool ok = false;
	/* Keep the token outside both the translation table and the UC
	 * pages writable by the VPU. Caller guarantees no physical aliases. */
	uintptr_t token = (uintptr_t)t, tab = (uintptr_t)table, buf = (uintptr_t)uc;
	if (!t || !quiesced || token > UINTPTR_MAX - sizeof(*t) ||
	    tab > UINTPTR_MAX - VENUS_UC_TABLE_BYTES || buf > UINTPTR_MAX - VENUS_HFI_SHARED_BYTES ||
	    (token < tab + VENUS_UC_TABLE_BYTES && tab < token + sizeof(*t)) ||
	    (token < buf + VENUS_HFI_SHARED_BYTES && buf < token + sizeof(*t))) return false;
	lck_mtx_lock(&darwin_smmu_lock);
	if (venus_map.owner || t->generation || !venus_smmu_layout() ||
	    venus_smmu_read(smmu + SMMU_SGFSR) ||
	    venus_uc_build(table, uc, venus_smmu_pa) != VENUS_HFI_SHARED_BYTES / 4096) goto out;
	darwin_cache_flush((uintptr_t)uc, (uintptr_t)uc + VENUS_HFI_SHARED_BYTES);
	darwin_cache_flush((uintptr_t)table, (uintptr_t)table + VENUS_UC_TABLE_BYTES);
	uint64_t root = venus_smmu_pa((uintptr_t)table);
	ok = venus_smmu_install(&venus_map, t, root);
out:
	lck_mtx_unlock(&darwin_smmu_lock);
	return ok;
}

static bool
venus_smmu_confirm(const struct venus_smmu_token *t)
{
	lck_mtx_lock(&darwin_smmu_lock);
	bool ok = venus_map.active && venus_smmu_owned(&venus_map, t) && venus_smmu_healthy(&venus_map);
	if (ok && venus_np.owner)
		ok = venus_np.active && venus_smmu_owned(&venus_np, venus_np.owner) && venus_smmu_healthy(&venus_np);
	lck_mtx_unlock(&darwin_smmu_lock);
	return ok;
}

static bool
venus_smmu_detach(struct venus_smmu_token *t, bool quiesced)
{
	if (!quiesced) return false;
	lck_mtx_lock(&darwin_smmu_lock);
	bool ok = !venus_np.owner && venus_smmu_restore(&venus_map, t);
	lck_mtx_unlock(&darwin_smmu_lock);
	return ok;
}
#endif
