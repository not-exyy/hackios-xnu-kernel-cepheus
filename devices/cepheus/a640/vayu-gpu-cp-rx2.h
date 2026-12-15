/* SPDX-License-Identifier: APSL-2.0
 * Cold A640 ring/SQE setup from the HakiOS Mi 9 donor. The marker and
 * separate CACHE_FLUSH_TS packet follow backend/a640_smoke_mapped.
 */
#include "vayu-gpu-sqe-image.h"

enum {
	V640_CP_RING = 0x01000000, V640_CP_SQE = 0x01100000, V640_CP_SCRATCH = 0x01200000,
	V640_CP_FENCE_BYTE = 0x80, V640_CP_MARKER = 0x600dc0de,
	V640_CP_RPTR = 0x02c02018, V640_CP_WPTR = 0x02c0201c,
	V640_CP_FAULT = 0x02c02084, V640_CP_IRQ = 0x02c0208c, V640_CP_PROTECT = 0x02c02090,
	V640_CP_BASE = 0x02c02000, V640_CP_CNTL = 0x02c02008, V640_CP_SQE_CNTL = 0x02c02020,
	V640_CP_SMR = 0x84010000u,
};

struct v640_cp_memory {
	uint64_t root[512], directory[512], ring_sqe_l3[512], scratch_l3[512];
	uint32_t ring[8192], sqe[8192], scratch[1024];
};
_Static_assert(sizeof(struct v640_cp_memory) == 21 * 4096, "graphics DMA allocation");

static bool
v640_cp_attach(struct v640_smmu_report *r, uint32_t cb, uint64_t page)
{
	const uint32_t gr1 = V640_KGSL_SMMU + r->page_bytes;
	const uint64_t ttbr = page | (1ULL << 48);
	const uint32_t smr = V640_KGSL_SMMU + SMMU_SMR(0), s2cr = V640_KGSL_SMMU + SMMU_S2CR(0);
	const struct v640_boot_word baseline[] = {
		V640_BOOT_WORD(smr, 0), V640_BOOT_BITS(s2cr, 2u << 16, 3u << 16),
		V640_BOOT_WORD(gr1 + SMMU_CBA2R(0), 0), V640_BOOT_WORD(gr1 + SMMU_CBAR(0), 0),
		V640_BOOT_BITS(cb + SMMU_CB_SCTLR, 0, 1),
		V640_BOOT_BITS(cb + SMMU_CB_FSR, 0, SMMU_FSR_ALL),
		V640_BOOT_WORD(V640_KGSL_SMMU + SMMU_SMR(V640_DOMAIN_SME), V640_DOMAIN_SMR),
	};
	const struct v640_boot_word config[] = {
		V640_BOOT_BITS(gr1 + SMMU_CBA2R(0), SMMU_CBA2R_64_BIT, 1),
		V640_BOOT_BITS(gr1 + SMMU_CBAR(0), SMMU_CBAR_STAGE_1, 0x0003f3ff),
		V640_BOOT_BITS(cb + SMMU_CB_TCR2, SMMU_TCR2, 0x0003801f),
		V640_BOOT_BITS(cb + SMMU_CB_TCR, SMMU_TCR_39_BITS, 0x80ffffff),
		V640_BOOT_WORD(cb + SMMU_CB_TTBR0, (uint32_t)ttbr),
		V640_BOOT_WORD(cb + SMMU_CB_TTBR0 + 4, (uint32_t)(ttbr >> 32)),
		V640_BOOT_WORD(cb + SMMU_CB_TTBR1, 0), V640_BOOT_WORD(cb + SMMU_CB_TTBR1 + 4, 0),
		V640_BOOT_WORD(cb + SMMU_CB_MAIR0, SMMU_MAIR0), V640_BOOT_WORD(cb + SMMU_CB_MAIR1, 0),
	};
	const struct v640_boot_word enable[] = {
		V640_BOOT_BITS(cb + SMMU_CB_SCTLR, 0x127, V640_DOMAIN_SCTLR_MASK),
		V640_BOOT_BITS(s2cr, 0, V640_DOMAIN_S2CR_MASK),
		V640_BOOT_WORD(smr, V640_CP_SMR),
	};
	return v640_boot_match(r, baseline, V640_ARRAY_COUNT(baseline)) &&
	    v640_boot_write(r, config, 2) &&
	    v640_boot_write(r, config + 2, V640_ARRAY_COUNT(config) - 2) &&
	    v640_domain_invalidate(r, cb, 1) && v640_boot_write(r, enable, 2) &&
	    v640_boot_write(r, enable + 2, 1);
}

static bool
v640_cp_configure(struct v640_smmu_report *r)
{
	static const struct v640_boot_word config[] = {
		{ 0x02c0f114, 0, 0 }, { 0x02c00058, 0, 0 },
		{ 0x02c02108, 1, 0 }, { 0x02c03004, 1, 0 }, { 0x02c21804, 1, 0 },
		{ 0x02c23814, 1, 0 }, { 0x02c27804, 1, 0 }, { 0x02c2f814, 1, 0 },
		{ 0x02c29804, 1, 0 }, { 0x02c25804, 1, 0 }, { 0x02c03800, 1, 0 },
		{ 0x02c2b804, 1, 0 }, { 0x02c2d804, 1, 0 }, { 0x02c3e040, 1, 0 },
		{ 0x02c00044, 3, 0 }, { 0x02c0142c, 0xffffffff, 0 },
		{ 0x02c03814, 0xffffffc0, 0 }, { 0x02c03818, 0x1ffff, 0 },
		{ 0x02c03824, 0xfffff000, 0 }, { 0x02c03828, 0x1ffff, 0 },
		{ 0x02c0381c, 0xfffff000, 0 }, { 0x02c03820, 0x1ffff, 0 },
		{ 0x02c0382c, 0x100000, 0 }, { 0x02c03830, 0, 0 },
		{ 0x02c03834, 0x1fffff, 0 }, { 0x02c03838, 0, 0 },
		{ 0x02c03860, 0x804, 0 }, { 0x02c0385c, 4, 0 },
		{ 0x02c02308, 0x2000140, 0 }, { 0x02c02304, 0x8040362c, 0 },
		{ 0x02c0230c, 0x80, 0 }, { 0x02c27800, 0x180000, 0 },
		{ 0x02c02634, 1, 0 }, { 0x02c23820, 0x14, 0 }, { 0x02c2d810, 4, 0 },
		{ 0x02c2b808, 4, 0 }, { 0x02c03804, 0x400000, 0 }, { 0x02c014d0, 0, 0 },
		{ 0x02c01400, 1, 0 }, { 0x02c0007c, 0x401fffff, 0 },
		{ 0x02c03864, 0x81, 0 }, { 0x02c23810, 0x4100000, 0 },
	};
	static const struct v640_boot_word bases[] = {
		V640_BOOT_WORD(0x02c020c0, V640_CP_SQE), V640_BOOT_WORD(0x02c020c4, 0),
		V640_BOOT_WORD(V640_CP_BASE, V640_CP_RING), V640_BOOT_WORD(V640_CP_BASE + 4, 0),
		V640_BOOT_WORD(V640_CP_CNTL, 0x0800020c),
	};
	v640_worker.count = 0;
	for (unsigned i = 0; i < V640_ARRAY_COUNT(config); ++i)
		v640_worker_store(config[i].address, config[i].value);
	return v640_domain_run(r) && v640_boot_write(r, bases, V640_ARRAY_COUNT(bases));
}

static bool
v640_cp_sample(struct v640_smmu_report *r, uint32_t cb, uint32_t gmucb)
{
	const struct v640_boot_word status[] = {
		V640_BOOT_WORD(V640_CP_RPTR, 0), V640_BOOT_WORD(V640_CP_WPTR, 0),
		V640_BOOT_WORD(V640_GX_RBBM_STATUS, 0), V640_BOOT_WORD(V640_GX_RBBM_IRQ, 0),
		V640_BOOT_WORD(V640_CP_FAULT, 0), V640_BOOT_WORD(V640_CP_IRQ, 0),
		V640_BOOT_WORD(V640_CP_PROTECT, 0), V640_BOOT_WORD(cb + SMMU_CB_FSR, 0),
		V640_BOOT_WORD(gmucb + SMMU_CB_FSR, 0), V640_BOOT_WORD(V640_KGSL_SMMU + SMMU_SGFSR, 0),
		V640_BOOT_WORD(V640_GX_GDSCR, 0), V640_BOOT_WORD(V640_GX_STATUS, 0),
		V640_BOOT_WORD(V640_GMU_RESET, 0), V640_BOOT_WORD(V640_GMU_FIRMWARE_RESULT, 0),
	};
	if (!v640_boot_read(r, status, V640_ARRAY_COUNT(status)))
		return false;
	uint32_t data[V640_ARRAY_COUNT(status)];
	for (unsigned i = 0; i < V640_ARRAY_COUNT(status); ++i)
		data[i] = v640_worker.items[i].value;
	r->gpu_cp.rptr = data[0];
	r->gpu_cp.wptr = data[1];
	r->gpu_cp.status = data[2];
	r->gpu_cp.irq = data[3];
	r->gpu_cp.fault = data[4];
	r->gpu_cp.cp_irq = data[5];
	r->gpu_cp.protect = data[6];
	r->gpu_cp.fsr = data[7];
	r->gpu_cp.gmufsr = data[8];
	r->gpu_cp.gfsr = data[9];
	const uint32_t irq_errors = (1u << 1) | (1u << 7) | (1u << 9) | (1u << 23) |
	    (1u << 24) | (1u << 25) | (1u << 28);
	return data[0] < 8192 && data[1] < 8192 && !(data[3] & irq_errors) && !data[4] && !data[6] &&
	    !((data[7] | data[8]) & SMMU_FSR_ALL) && !data[9] && data[10] != UINT32_MAX &&
	    (data[10] >> 31) && !(data[11] & 0xc0) && !data[12] && data[13] == 0xbabefaceu;
}

static bool
v640_cp_submit(struct v640_smmu_report *r, struct v640_cp_memory *m, uint32_t cb, uint32_t gmucb,
    unsigned start, const uint32_t *packet, unsigned words)
{
	const unsigned target = start + words;
	if (target >= V640_ARRAY_COUNT(m->ring))
		return false;
	const uint64_t ready_deadline = READ_SYSREG(CNTVCT_EL0) + 2 * READ_SYSREG(CNTFRQ_EL0);
	for (;;) {
		if (!v640_cp_sample(r, cb, gmucb) || r->gpu_cp.rptr != start || r->gpu_cp.wptr != start)
			return false;
		if (!(r->gpu_cp.status & ~1u))
			break;
		if (READ_SYSREG(CNTVCT_EL0) >= ready_deadline)
			return false;
		v640_rx_delay(100);
	}
	memcpy(m->ring + start, packet, 4 * words);
	clean_dcache((uintptr_t)(m->ring + start), (uintptr_t)(m->ring + target));
	r->gpu_cp.submitted = target;
	if (!v640_gx_notify(r, V640_CP_WPTR, target))
		return false;
	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + 2 * READ_SYSREG(CNTFRQ_EL0);
	do {
		if (!v640_cp_sample(r, cb, gmucb) || r->gpu_cp.wptr != target)
			return false;
		if (r->gpu_cp.rptr == target && !(r->gpu_cp.status & ~1u)) {
			r->gpu_cp.completed = target;
			return true;
		}
		v640_rx_delay(100);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);
	return false;
}

static void
v640_cp_trial(struct v640_smmu_report *r, uint32_t gmucb)
{
	const uint64_t limit = (1ULL << 36) - 1;
	uint64_t page = limit;
	if (r->domain.bank != 1 || r->page_bytes != 4096 ||
	    EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, 21, &page)) ||
	    !page || (page & 4095) || page > limit - (sizeof(struct v640_cp_memory) - 1))
		return;
	struct v640_cp_memory *m = (void *)(uintptr_t)page;
	memset(m, 0, sizeof(*m));
	m->root[0] = (page + 0x1000) | 3;
	m->directory[8] = (page + 0x2000) | 3;
	m->directory[9] = (page + 0x3000) | 3;
	for (unsigned i = 0; i < 8; ++i) {
		m->ring_sqe_l3[i] = ((uintptr_t)m->ring + 4096 * i) | 0xe43;
		m->ring_sqe_l3[256 + i] = ((uintptr_t)m->sqe + 4096 * i) | 0xec3;
	}
	m->scratch_l3[0] = (uintptr_t)m->scratch | 0xe43;
	memcpy(m->sqe, v640_cp_sqe + 1, sizeof(v640_cp_sqe) - 4);
	flush_dcache(page, page + sizeof(*m));
	r->gpu_cp.sqe = m->sqe[0];
	r->gpu_cp.phase = 1;
	const uint32_t cb = V640_KGSL_SMMU + r->cb_base;
	if (!v640_cp_attach(r, cb, page))
		return;
	r->gpu_cp.phase = 2;
	if (!v640_cp_configure(r) || !v640_gx_notify(r, V640_CP_SQE_CNTL, 1))
		return;
	r->gpu_cp.phase = 3;
	const uint32_t init[] = { 0x70c80008, 0x2f, 3, 0x20000000, 0, 0, 0, 0, 0 };
	if (!v640_cp_submit(r, m, cb, gmucb, 0, init, V640_ARRAY_COUNT(init)))
		return;
	r->gpu_cp.init_rptr = r->gpu_cp.rptr;
	r->gpu_cp.phase = 4;
	const uint32_t zap[] = { 0x70e60001, 0 };
	if (!v640_cp_submit(r, m, cb, gmucb, 9, zap, V640_ARRAY_COUNT(zap)))
		return;
	r->gpu_cp.zap_rptr = r->gpu_cp.rptr;
	r->gpu_cp.phase = 5;
	volatile uint32_t *scratch = m->scratch;
	flush_dcache((uintptr_t)scratch, (uintptr_t)scratch + 4096);
	if (scratch[0] || scratch[V640_CP_FENCE_BYTE / 4])
		return;
	r->gpu_cp.expected_fence = (uint32_t)READ_SYSREG(CNTVCT_EL0) | 0x80000000u;
	const uint32_t smoke[] = { 0x703d8003, V640_CP_SCRATCH, 0, V640_CP_MARKER,
	    0x70460004, 4, V640_CP_SCRATCH + V640_CP_FENCE_BYTE, 0, r->gpu_cp.expected_fence };
	if (!v640_cp_submit(r, m, cb, gmucb, 11, smoke, V640_ARRAY_COUNT(smoke)))
		return;
	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0) / 10;
	do {
		flush_dcache((uintptr_t)scratch, (uintptr_t)scratch + 4096);
		r->gpu_cp.fence = scratch[V640_CP_FENCE_BYTE / 4];
		r->gpu_cp.marker = scratch[0];
		if (r->gpu_cp.fence)
			break;
		v640_rx_delay(100);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);
	if (r->gpu_cp.fence == r->gpu_cp.expected_fence && r->gpu_cp.marker == V640_CP_MARKER &&
	    v640_cp_sample(r, cb, gmucb) && r->gpu_cp.rptr == 20 && r->gpu_cp.wptr == 20 &&
	    !(r->gpu_cp.status & ~1u))
		r->gpu_cp.phase = 6;
}
