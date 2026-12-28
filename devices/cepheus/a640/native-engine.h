/* SPDX-License-Identifier: APSL-2.0
 * Cepheus 24B156 diagnostic engine. The caller holds the RX2 floor continuously
 * and ends the diagnostic boot with a cold reset. The normal driver owns no
 * resources from this single attempt. Include in the board/adreno.c TU.
 */
#ifndef CEPHEUS_NATIVE_ENGINE_H
#define CEPHEUS_NATIVE_ENGINE_H

#include "smmu.h"
#include "adreno640_hfi_plan.h"
#include "adreno640_vayu_clock.h"
#include "adreno640_vayu_hfi.h"
#include "native-memory.h"
#include "native-stock.h"

#define V640_GMU_STAGING 1
#define V640_ZAP_STAGING 1
#define V640_CP_STAGING 1

/* XNU controls this scratch space until the cold reset. A table or DMA page
 * already visible to a bus master must survive partial startup failures. */
struct v640_native_dma {
	vm_offset_t va;
	uint64_t pa;
};
static struct v640_native_dma v640_gmu_dma, v640_cp_dma, v640_metadata;
static struct v640_native_dma v640_blit_dma;
static struct v640_native_dma v640_render_dma;
static struct v640_native_dma v640_compute_dma;
static uint32_t v640_native_mode;
static bool v640_native_gx345;
extern bool hakios_loader_stop_requested(void);

/* Confirm the same stock PERF row in the live ARC data before sending
 * the unchanged PERF_TABLE. This check is specific to the optional GX test. */
static bool
v640_native_opp(const struct hfi_perf_table *perf)
{
	if (!v640_native_gx345)
		return true;
	if (perf->gpu_levels != 6 || perf->gmu_levels != 2 ||
	    perf->gpu[2].khz != 345000 || perf->gpu[2].vote != 0x00800204 ||
	    perf->gpu[2].acd != UINT32_MAX || perf->gmu[1].vote != 0x00400202 ||
	    perf->gmu[1].khz != 200000)
		return false;
	for (unsigned i = 0; i < perf->gpu_levels; i++) {
		if (i != 2 && (perf->gpu[i].khz == 345000 || perf->gpu[i].vote == 0x00800204))
			return false;
	}
	return true;
}
static bool v640_blit_verified;
static bool v640_render_verified;
static bool v640_compute_verified;
static vm_offset_t v640_cmd_db_va;

static bool
v640_alloc_dma(struct v640_native_dma *dma, vm_size_t bytes)
{
	const vm_size_t rounded = round_page(bytes);
	const uint64_t limit = (1ull << 36) - 1;
	if (!rounded || dma->va || kmem_alloc_contig(kernel_map, &dma->va, rounded, PAGE_MASK,
	    (uint32_t)(limit / PAGE_SIZE), 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return false;
	dma->pa = kvtophys(dma->va);
	if (!dma->pa || (dma->pa & PAGE_MASK) || dma->pa > limit - (rounded - 1))
		return false;
	for (vm_size_t off = 0; off < rounded; off += 4096) {
		if (kvtophys(dma->va + off) != dma->pa + off)
			return false;
	}
	return true;
}

struct v640_window {
	uint32_t base, bytes;
	vm_offset_t va;
};
static struct v640_window v640_windows[] = {
	/* GCC XO measurement, PLL vote, debug mux and GPU branches */
	{ 0x00140000, 0x4000, 0 }, { 0x00150000, 0x4000, 0 },
	{ 0x00160000, 0x4000, 0 }, { 0x00170000, 0x4000, 0 },
	{ 0x02c00000, 0x40000, 0 }, /* GX */
	{ 0x02c68000, 0x28000, 0 }, /* GMU, TCM, RSCC */
	{ 0x02c90000, 0x4000, 0 }, { 0x02ca0000, 0x10000, 0 }, /* GPUCC, KGSL SMMU */
	{ 0x0b294000, 0x4000, 0 }, { 0x0b490000, 0x4000, 0 }, /* GPU PDC */
	{ 0x0c3f0000, 0x4000, 0 }, /* command DB descriptor */
};
static bool v640_io_failed;

static vm_offset_t
v640_register(uint32_t address)
{
	for (unsigned i = 0; i < sizeof(v640_windows) / sizeof(v640_windows[0]); ++i) {
		const struct v640_window *w = &v640_windows[i];
		uint32_t offset = address - w->base;
		if (!(offset & 3) && offset < w->bytes && w->va)
			return w->va + offset;
	}
	printf("adreno: A640 unbound register %#x\n", address);
	v640_io_failed = true;
	return 0;
}

static uint32_t
v640_rx_read(uint32_t address)
{
	vm_offset_t va = v640_register(address);
	return va && !v640_io_failed ? rd(va) : UINT32_MAX;
}

static void
v640_rx_write(uint32_t address, uint32_t value)
{
	vm_offset_t va = v640_register(address);
	if (va && !v640_io_failed) {
		wr(va, value);
		/* Match the RX2 worker's completion barrier between MMIO operations. */
		hakios_barrier();
	}
}

static void v640_rx_delay(unsigned us) { spin_us(us); }

enum { V640_WORKER_OK = 1, V640_WORKER_TIMEOUT = 2, V640_NATIVE_WORDS = 544 };
static struct {
	unsigned count;
	struct { uint32_t address, value; bool write; } items[V640_NATIVE_WORDS];
} v640_worker;

static void
v640_enqueue(uint32_t address, uint32_t value, bool write)
{
	if (v640_worker.count == V640_NATIVE_WORDS) {
		v640_io_failed = true;
		return;
	}
	unsigned i = v640_worker.count++;
	v640_worker.items[i].address = address;
	v640_worker.items[i].value = value;
	v640_worker.items[i].write = write;
}
static void v640_worker_add(uint32_t a) { v640_enqueue(a, 0, false); }
static void v640_worker_store(uint32_t a, uint32_t v) { v640_enqueue(a, v, true); }

static uint32_t
v640_worker_run(uint32_t *last)
{
	for (unsigned i = 0; i < v640_worker.count; ++i) {
		*last = v640_worker.items[i].address;
		if (!v640_register(*last) || v640_io_failed) return V640_WORKER_TIMEOUT;
	}
	for (unsigned i = 0; i < v640_worker.count; ++i) {
		*last = v640_worker.items[i].address;
		if (v640_worker.items[i].write) v640_rx_write(*last, v640_worker.items[i].value);
		else v640_worker.items[i].value = v640_rx_read(*last);
	}
	hakios_barrier();
	return v640_io_failed ? V640_WORKER_TIMEOUT : V640_WORKER_OK;
}

#define fb_reply(kind, message) printf("adreno: A640 %s\n", (message))
#include "native-inventory.h"

static bool
v640_prepare_gmu_pages(void)
{
	struct v640_gmu_memory *m = (void *)v640_gmu_dma.va;
	if (!v640_gmu_build_tables(m, v640_gmu_dma.pa)) return false;
	memcpy(m->icache, v640_gmu_fw_3, sizeof(v640_gmu_fw_3));
	memcpy(m->dcache + 0x13000, v640_gmu_fw_6, sizeof(v640_gmu_fw_6));
	if (!a640_vayu_hfi_page(m->hfi, sizeof(m->hfi))) return false;
	hakios_cache_flush((uintptr_t)m, (uintptr_t)m + sizeof(*m));
	return true;
}

extern void _disable_preemption(void);
extern void _enable_preemption(void);

static bool
v640_pas(struct v640_smmu_report *r, unsigned index, uint32_t op, uint32_t argc,
    uint64_t second, uint64_t third)
{
	uint64_t answer = UINT64_MAX;
	int rc = SCM_BUSY;
	/* A preempted TrustZone session resumes on the issuing core. BUSY is a
	 * completed call, so its ordinary sleep/retry must occur with preemption enabled. */
	for (unsigned i = 0; i < SCM_BUSY_TRIES && rc == SCM_BUSY; ++i) {
		if (i) sleep_ms(SCM_BUSY_WAIT_MS);
		_disable_preemption();
		rc = hakios_scm_once(SCM_64 | SCM_SIP | op, argc, 13, second, third, &answer);
		_enable_preemption();
	}
	r->gpu_zap.status[index] = (uint32_t)rc;
	r->gpu_zap.answer_low[index] = (uint32_t)answer;
	r->gpu_zap.answer_high[index] = (uint32_t)(answer >> 32);
	printf("adreno: A640 PAS op=%#x status=%d answer=%#llx\n", op, rc, (unsigned long long)answer);
	return rc == 0 && answer == 0;
}

static bool
v640_zap_trial(struct v640_smmu_report *r)
{
	const uint64_t base = 0x0000000098f15000ULL;
	const size_t segment = 4096;
	/* RX2 validates the stock carveout before handing over this cold boot.
	 * PAS receives the original signed MDT and selects its authenticated body. */
	_Static_assert(sizeof(v640_zap_mdt) == 6860 && sizeof(v640_zap_body) == 1968, "stock ZAP sizes");
	memcpy((void *)v640_metadata.va, v640_zap_mdt, sizeof(v640_zap_mdt));
	hakios_cache_flush(v640_metadata.va, v640_metadata.va + PAGE_SIZE);
	r->gpu_zap.phase = 1;
	if (!v640_pas(r, 0, SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, v640_metadata.pa, 0) ||
	    !v640_pas(r, 1, SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, base, segment))
		return false;
	r->gpu_zap.phase = 2;
	const vm_offset_t page = (vm_offset_t)base & ~(vm_offset_t)PAGE_MASK;
	vm_offset_t mapping = ml_io_map_unmappable(page, PAGE_SIZE, VM_WIMG_WCOMB);
	if (!mapping) return false;
	volatile uint32_t *body = (volatile uint32_t *)(mapping + base - page);
	for (size_t i = 0; i < segment / 4; ++i)
		body[i] = i < sizeof(v640_zap_body) / 4 ? v640_zap_body[i] : 0;
	hakios_barrier();
	ml_io_unmap(mapping, PAGE_SIZE);
	r->gpu_zap.phase = 3;
	if (!v640_pas(r, 2, SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, 0, 0)) return false;
	r->gpu_zap.phase = 4;
	return true;
}

#include "native-sequence.h"
#undef fb_reply

/* Enable the CX domain and just the three provider clocks before touching KGSL.
 * The clock trial's restore path is intentionally outside this cold-boot handoff. */
static bool
v640_native_smmu_clocks(struct v640_smmu_report *r)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	const uint32_t state = V640_BIT_OFF | V640_BIT_ON;
	if ((v640_rx_read(V640_CFG_AHB) & state) != 1 ||
	    v640_rx_read(V640_CX) != 0x222001 || v640_rx_read(V640_CX_ACK) != 0x5ff4)
		return false;
	r->stage = 1;
	v640_bits(&io, V640_CX, 1, 0);
	if (!v640_wait(&io, V640_CX_ACK, V640_BIT_OFF, V640_BIT_OFF) ||
	    (v640_rx_read(V640_CX) & (V640_BIT_OFF | 3)) != V640_BIT_OFF)
		return false;
	for (unsigned i = 0; i < 3; ++i) {
		uint32_t addr = v640_smmu_clocks[i];
		if (v640_rx_read(addr) == UINT32_MAX) return false;
		v640_bits(&io, addr, 1, 1);
		if (!v640_wait(&io, addr, i == 2 ? 1 : state, 1)) return false;
	}
	r->ahb_hz = v640_measure(&io, 0x10);
	r->stage = 2;
	return r->ahb_hz >= 1000000 && !v640_io_failed;
}

static bool
adreno640_native_engine(void)
{
	static unsigned attempted;
	static struct v640_smmu_report r;
	if (__atomic_exchange_n(&attempted, 1, __ATOMIC_ACQ_REL)) return false;
	PE_parse_boot_argn("adreno_native", &v640_native_mode, sizeof(v640_native_mode));
	if (!adreno640_inspect_firmware() ||
	    !v640_alloc_dma(&v640_gmu_dma, sizeof(struct v640_gmu_memory)) ||
	    !v640_alloc_dma(&v640_cp_dma, sizeof(struct v640_cp_memory)) ||
	    !v640_alloc_dma(&v640_metadata, PAGE_SIZE) ||
	    (v640_native_mode >= 3 && !v640_alloc_dma(&v640_blit_dma, sizeof(struct v640_blit_pages))) ||
	    (v640_native_mode == 5 && !v640_alloc_dma(&v640_render_dma, sizeof(struct v640_render_pages))) ||
	    (v640_native_mode == 4 && !v640_alloc_dma(&v640_compute_dma, sizeof(struct v640_compute_pages)))) {
		printf("adreno: A640 native stock or DMA preflight failed\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(v640_windows) / sizeof(v640_windows[0]); ++i) {
		struct v640_window *w = &v640_windows[i];
		w->va = ml_io_map_unmappable(w->base, w->bytes, VM_WIMG_IO);
		if (!w->va) return false;
	}
	v640_cmd_db_va = ml_io_map_unmappable(0x85f20000, 0x20000, VM_WIMG_WCOMB);
	if (!v640_cmd_db_va || !v640_native_smmu_clocks(&r)) goto done;
	v640_smmu_read(&r);
	if (r.stage == 5 && r.worker_status == V640_WORKER_OK)
		(void)v640_smmu_domain_trial(&r, V640_SMMU_GPU_GX);
done:
	if (v640_native_gx345) {
		printf("adreno-native: GX test MHz=345 row=2 perf_ack=%#x perf_echo=%#x perf_result=%u "
		    "vote_ack=%#x vote_echo=%#x vote_result=%u measured_hz=%u\n",
		    r.gmu_boot.ack, r.gmu_boot.echo, r.gmu_boot.verdict,
		    r.gpu_gx.ack[2], r.gpu_gx.echo[2], r.gpu_gx.verdict[2], r.gpu_gx.hz);
	}
	printf("adreno: A640 native CP baseline status=%#x irq=%#x cpirq=%#x protect=%#x io_failed=%u mismatch=%#x expected=%#x observed=%#x\n",
	    r.gpu_cp.status, r.gpu_cp.irq, r.gpu_cp.cp_irq, r.gpu_cp.protect,
	    (unsigned)v640_io_failed, r.gmu_boot.mismatch_register, r.gmu_boot.expected, r.gmu_boot.observed);
	printf("adreno: A640 native smmu=%u bank=%u domain=%u GMU=%u Hz tcm=%u/%u boot=%u fw=%#x HFI=%#x BW=%u GX=%u/%u Hz ZAP=%u CP=%u\n",
	    r.stage, r.domain.bank, r.domain.phase, r.gmu_tcm.hz, r.gmu_tcm.phase, r.gmu_tcm.verified,
	    r.gmu_boot.phase, r.gmu_boot.fw, r.gmu_boot.version, r.gmu_bw.phase, r.gpu_gx.phase,
	    r.gpu_gx.hz, r.gpu_zap.phase, r.gpu_cp.phase);
	printf("adreno: A640 native submit=%u complete=%u RPTR=%u WPTR=%u fence=%#x expected=%#x marker=%#x CPfault=%#x GMUfsr=%#x GPUfsr=%#x global=%#x GXoff=%u reset=%u\n",
	    r.gpu_cp.submitted, r.gpu_cp.completed, r.gpu_cp.rptr, r.gpu_cp.wptr,
	    r.gpu_cp.fence, r.gpu_cp.expected_fence, r.gpu_cp.marker, r.gpu_cp.fault,
	    r.gpu_cp.gmufsr, r.gpu_cp.fsr, r.gpu_cp.gfsr, r.gpu_gx.off_confirmed,
	    r.gmu_boot.reset_confirmed);
	if (v640_native_mode >= 6)
		return !v640_io_failed && r.gpu_cp.phase == 6 && v640_blit_verified &&
		    r.gpu_gx.phase == 6 && !r.gmu_boot.cm3_reset && !r.gpu_gx.oob_release;
	return !v640_io_failed && r.gpu_cp.phase == 6 && r.gpu_gx.off_confirmed && r.gmu_boot.reset_confirmed &&
	    (v640_native_mode < 3 || v640_blit_verified) &&
	    (v640_native_mode != 5 || v640_render_verified) &&
	    (v640_native_mode != 4 || v640_compute_verified);
}
#undef V640_CP_STAGING
#undef V640_ZAP_STAGING
#undef V640_GMU_STAGING
#endif
