/* SPDX-License-Identifier: APSL-2.0
 * Stock cepheus ZAP through Qualcomm PAS, following the Mi 9 HakiOS driver.
 */
#include "vayu-gpu-zap-image.h"

/* The COFF target can represent an enum above INT_MAX as a signed int. */
static const uint64_t V640_ZAP_BASE = 0x0000000098f15000ULL;
_Static_assert(V640_ZAP_BASE == 0x0000000098f15000ULL, "ZAP physical address must be zero-extended");
enum {
	V640_ZAP_RESERVED = 0x2000,
	V640_ZAP_SEGMENT = 0x1000, V640_ZAP_IMAGE_ID = 13,
	V640_ZAP_CALLS = 3, V640_ZAP_EFI_GAP = 0x100,
};
static struct {
	uint64_t stack, metadata;
	volatile uint32_t stage, done;
	volatile uint32_t status[V640_ZAP_CALLS], calls[V640_ZAP_CALLS];
	volatile uint64_t response[V640_ZAP_CALLS];
	volatile uint64_t esr, far, elr;
} v640_zap __attribute__((aligned(64)));
_Static_assert(__builtin_offsetof(__typeof__(v640_zap), done) == 20, "PAS worker mailbox");
_Static_assert(__builtin_offsetof(__typeof__(v640_zap), esr) == 72, "PAS worker fault ABI");

/* CPU_ON enters with no stack or translation. Give the worker a private
 * stack after verifying the same EL1 MMU/cache state as the KGSL worker.
 */
extern char v640_zap_entry[], v640_zap_entry_end[];
__asm__(
	".text\n"
	".balign 64\n"
	".globl v640_zap_entry\n"
	"v640_zap_entry:\n"
	"msr daifset, #0xf\n"
	"mrs x1, CurrentEL\n"
	"cmp x1, #4\n"
	"b.ne 1f\n"
	"mrs x1, SCTLR_EL1\n"
	"tbnz x1, #0, 1f\n"
	"tbnz x1, #2, 1f\n"
	"ldr x1, [x0]\n"
	"mov sp, x1\n"
	"msr tpidr_el1, x0\n"
	"adr x1, 3f\n"
	"msr vbar_el1, x1\n"
	"isb\n"
	"bl v640_zap_worker\n"
	"1: mov w0, #2\n"
	"movk w0, #0x8400, lsl #16\n"
	"smc #0\n"
	"2: wfe\n"
	"b 2b\n"
	".balign 2048\n"
	"3:\n"
	".rept 16\n"
	"b 4f\n"
	".balign 128\n"
	".endr\n"
	"4:\n"
	"mrs x0, tpidr_el1\n"
	"mrs x1, esr_el1\n"
	"mrs x2, far_el1\n"
	"mrs x3, elr_el1\n"
	"stp x1, x2, [x0, #72]\n"
	"str x3, [x0, #88]\n"
	"mov w1, #2\n"
	"str w1, [x0, #20]\n"
	"dsb sy\n"
	"b 1b\n"
	".globl v640_zap_entry_end\n"
	"v640_zap_entry_end:\n"
);

static inline __attribute__((always_inline)) bool
v640_zap_call(volatile __typeof__(v640_zap) *work, unsigned index, uint32_t function,
    uint32_t arginfo, uint64_t second, uint64_t third)
{
	uint64_t session = 0, result = 1, answer = UINT64_MAX;
	work->stage = index + 1;
	__asm__ volatile("dsb sy" ::: "memory");
	for (unsigned attempt = 0; attempt < 100 && result == 1; ++attempt) {
		register uint64_t x0 __asm__("x0") = attempt ? 1 : function;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = V640_ZAP_IMAGE_ID;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = 0;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;
		__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
		    "+r"(x5), "+r"(x6), "+r"(x7) ::
		    "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		result = x0;
		answer = x1;
		work->status[index] = (uint32_t)result;
		work->response[index] = answer;
		work->calls[index] = attempt + 1;
	}
	return (int32_t)result == 0 && answer == 0;
}

static void __attribute__((used, noinline))
v640_zap_worker(volatile __typeof__(v640_zap) *work)
{
	volatile uint32_t *metadata = (volatile void *)(uintptr_t)work->metadata;
	for (unsigned i = 0; i < V640_ZAP_RESERVED / 4; ++i)
		metadata[i] = i < sizeof(v640_zap_mdt) / 4 ? v640_zap_mdt[i] : 0;
	/* The pages are exclusively owned and written with SCTLR_EL1.C off.
	 * Leave them untouched from INIT_IMAGE through PSCI.
	 */
	if (v640_zap_call(work, 0, 0x42000201, 0x82, work->metadata, 0) &&
	    v640_zap_call(work, 1, 0x42000202, 3, V640_ZAP_BASE, V640_ZAP_SEGMENT)) {
		volatile uint32_t *body = (volatile void *)(uintptr_t)V640_ZAP_BASE;
		work->stage = 0x20;
		__asm__ volatile("dsb sy" ::: "memory");
		body[0] = v640_zap_body[0];
		__asm__ volatile("dsb sy" ::: "memory");
		work->stage = 0x21;
		for (unsigned i = 1; i < V640_ZAP_SEGMENT / 4; ++i)
			body[i] = i < sizeof(v640_zap_body) / 4 ? v640_zap_body[i] : 0;
		work->stage = 0x22;
		if (v640_zap_call(work, 2, 0x42000205, 1, 0, 0))
			work->stage = 4;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	work->done = 1;
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
v640_zap_reserved(uint32_t *type, uint32_t *bounds)
{
	static uint8_t map[65536] __attribute__((aligned(8)));
	uint64_t size = sizeof(map), key, stride;
	uint32_t version;
	*type = UINT32_MAX;
	*bounds = 0;
	if (EFI_ERROR(BS->get_memory_map(&size, map, &key, &stride, &version)) ||
	    stride < sizeof(efi_memory_descriptor) || stride % 8 || !size || size > sizeof(map) || size % stride)
		return false;
	const uint64_t base = V640_ZAP_BASE, end = base + V640_ZAP_RESERVED;
	bool below = false, above = false;
	uint32_t reservation = V640_ZAP_EFI_GAP;
	for (uint64_t at = 0; at < size; at += stride) {
		const efi_memory_descriptor *d = (const void *)(map + at);
		if (d->pages > (UINT64_MAX - d->phys_start) / 4096)
			return false;
		const uint64_t stop = d->phys_start + 4096 * d->pages;
		below |= stop <= base;
		above |= d->phys_start >= end;
		if (d->phys_start >= end || stop <= base)
			continue;
		if (d->type != 0) {
			*type = d->type;
			return false;
		}
		reservation = 0;
	}
	/* The pinned cepheus DT marks the range no-map. U-Boot can omit
	 * this hole from its EFI descriptors altogether. Reject any overlap
	 * with an EFI-owned region before asking PAS for memory setup.
	 */
	*type = reservation;
	*bounds = (below ? 1u : 0u) | (above ? 2u : 0u);
	return true;
}

static bool
v640_zap_trial(struct v640_smmu_report *r)
{
	const uint64_t mpidr = 7ULL << PLAT->core_shift;
	if (!v640_zap_reserved(&r->gpu_zap.memory_type, &r->gpu_zap.map_bounds))
		return false;
	r->gpu_zap.phase = 0x10;
	if (PLAT != &platform_cepheus || PLAT->psci_hvc || (READ_SYSREG(MPIDR_EL1) & 0xffffff) == mpidr)
		return false;
	r->gpu_zap.affinity = (uint32_t)psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0);
	if (r->gpu_zap.affinity != 1)
		return false;
	r->gpu_zap.phase = 0x11;
	const uint64_t limit = (1ULL << 36) - 1;
	uint64_t page = UINT32_MAX;
	efi_status allocation = BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, 3, &page);
	r->gpu_zap.alloc32 = (uint32_t)allocation;
	if (EFI_ERROR(allocation)) {
		/* The PAS64 ABI takes a physical address in x3. Use the
		 * provider's normal DRAM when it has no free DMA32 pages.
		 */
		page = limit;
		allocation = BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, 3, &page);
		r->gpu_zap.alloc36 = (uint32_t)allocation;
	}
	if (EFI_ERROR(allocation) || !page || (page & 4095) || page > limit - 0x2fff)
		return false;
	r->gpu_zap.metadata = (uint32_t)page;
	r->gpu_zap.metadata_hi = (uint32_t)(page >> 32);
	r->gpu_zap.phase = 0x12;
	memset(&v640_zap, 0, sizeof(v640_zap));
	for (unsigned i = 0; i < V640_ZAP_CALLS; ++i) {
		v640_zap.status[i] = UINT32_MAX;
		v640_zap.response[i] = UINT64_MAX;
	}
	v640_zap.stack = page + 0x3000;
	v640_zap.metadata = page;
	const uintptr_t work = (uintptr_t)&v640_zap;
	flush_dcache(page, page + 0x3000);
	flush_dcache(work, work + sizeof(v640_zap));
	clean_dcache((uintptr_t)v640_zap_entry, (uintptr_t)v640_zap_entry_end);
	if (psci_call(PSCI_CPU_ON, mpidr, (uintptr_t)v640_zap_entry, work)) {
		r->gpu_zap.worker = V640_WORKER_REFUSED;
		return false;
	}

	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + 3 * READ_SYSREG(CNTFRQ_EL0);
	do {
		flush_dcache(work, work + sizeof(v640_zap));
		if (psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0) == 1) {
			flush_dcache(work, work + sizeof(v640_zap));
			r->gpu_zap.worker = v640_zap.done == 1 ? V640_WORKER_OK : V640_WORKER_MODE;
			break;
		}
		v640_rx_delay(1000);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);
	flush_dcache(work, work + sizeof(v640_zap));
	if (!r->gpu_zap.worker) {
		r->gpu_zap.worker = V640_WORKER_TIMEOUT;
		r->worker_status = V640_WORKER_TIMEOUT;
	}
	r->gpu_zap.phase = v640_zap.stage;
	r->gpu_zap.esr = (uint32_t)v640_zap.esr;
	r->gpu_zap.far = (uint32_t)v640_zap.far;
	r->gpu_zap.elr = (uint32_t)v640_zap.elr;
	r->gpu_zap.far_hi = (uint32_t)(v640_zap.far >> 32);
	r->gpu_zap.elr_hi = (uint32_t)(v640_zap.elr >> 32);
	for (unsigned i = 0; i < V640_ZAP_CALLS; ++i) {
		r->gpu_zap.status[i] = v640_zap.status[i];
		r->gpu_zap.calls[i] = v640_zap.calls[i];
		r->gpu_zap.answer_low[i] = (uint32_t)v640_zap.response[i];
		r->gpu_zap.answer_high[i] = (uint32_t)(v640_zap.response[i] >> 32);
	}
	return r->gpu_zap.worker == V640_WORKER_OK && r->gpu_zap.phase == 4;
}
