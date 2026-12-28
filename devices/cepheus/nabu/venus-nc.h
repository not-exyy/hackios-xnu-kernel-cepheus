/* XNU ARM64, cepheus. Include after venus-smmu.h, venus-pas.h and
 * venus-boot.h. One serialized owner, on a sleepable thread outside the
 * SMMU lock. Both allocations must be dedicated, private, wired XNU RAM.
 * Enter before attach. Check immediately after attach and again at HFI
 * handoff. Exit even on failed enter, only after DMA quiescence, PAS stop,
 * boot restore and SMMU detach. Retain the allocations on exit failure.
 *
 * ARM pmap_set_cache_attributes updates managed CPU mappings, synchronizes
 * their TLBs and handles the cache transition. WCOMB on managed DRAM is
 * Normal NC in this kernel. Never add a second mapping of the UC pages. */
#ifndef CEPHEUS_VENUS_NC_H
#define CEPHEUS_VENUS_NC_H

/* osfmk/vm/pmap.h declares these only under MACH_KERNEL_PRIVATE.
 * The BSD camera translation unit already includes it for ppnum_t. */
#ifndef MACH_KERNEL_PRIVATE
extern unsigned int pmap_cache_attributes(ppnum_t);
extern void pmap_set_cache_attributes(ppnum_t, unsigned int);
#endif

enum { VNC_PAGE = 16384, VNC_COUNT = VENUS_HFI_SHARED_BYTES / VNC_PAGE };
_Static_assert(VENUS_HFI_SHARED_BYTES == 0x300000 && VNC_COUNT == 192 &&
    VENUS_IOVA_FIRST == 0x25800000 && VENUS_UC_TABLE_BYTES == VNC_PAGE &&
    VM_WIMG_WCOMB == 6 && VM_WIMG_DEFAULT == 2, "Review cepheus WIMG and UC layout");

static struct {
	uintptr_t base;
	const volatile uint64_t *table;
	ppnum_t frame[VNC_COUNT], root;
	unsigned changed;
	const struct venus_smmu_token *owner;
	uint64_t generation;
	bool ready;
} venus_nc;

static bool
venus_nc_detached(void)
{
	return !venus_pas_owner && !venus_map.owner && !venus_map.active && !venus_map.sync_needed;
}

static bool
venus_nc_fault(const char *phase, unsigned i)
{
	say("venus-nc: refused=%s index=%u retained=%u\n", phase, i, venus_nc.changed);
	return false;
}

/* Verify the four SMMU granules of each 16 KiB XNU page. No assumption
 * of contiguity between pages. Reject PIL, holes and unmanaged memory. */
static bool
venus_nc_frame(uintptr_t va, ppnum_t *pn, bool record)
{
	uint64_t pa = kvtophys(va);
	if (!venus_uc_pa_valid(pa) || pa % VNC_PAGE) return false;
	ppnum_t frame = (ppnum_t)(pa >> 14);
	if (!pmap_valid_page(frame) || (!record && *pn != frame)) return false;
	for (unsigned j = 4096; j < VNC_PAGE; j += 4096)
		if (kvtophys(va + j) != pa + j) return false;
	if (record) *pn = frame;
	return true;
}

static bool
venus_nc_verify(const char *phase)
{
	if (!venus_nc_frame((uintptr_t)venus_nc.table, &venus_nc.root, false) ||
	    pmap_cache_attributes(venus_nc.root) != VM_WIMG_DEFAULT) return venus_nc_fault("root", 0);
	for (unsigned i = 0; i < VNC_COUNT; i++) {
		unsigned want = i < venus_nc.changed ? VM_WIMG_WCOMB : VM_WIMG_DEFAULT;
		if (!venus_nc_frame(venus_nc.base + i * VNC_PAGE, &venus_nc.frame[i], false) ||
		    pmap_cache_attributes(venus_nc.frame[i]) != want) return venus_nc_fault(phase, i);
	}
	return true;
}

static inline bool
venus_nc_enter(uint8_t *uc, uint64_t *table)
{
	uintptr_t va = (uintptr_t)uc, tab = (uintptr_t)table;
	uintptr_t lo = (uintptr_t)&venus_nc, hi = (uintptr_t)(&venus_nc + 1);
	if (leaving || !va || !tab || (va | tab) % VNC_PAGE ||
	    va > UINTPTR_MAX - VENUS_HFI_SHARED_BYTES || tab > UINTPTR_MAX - VNC_PAGE ||
	    (va < tab + VNC_PAGE && tab < va + VENUS_HFI_SHARED_BYTES) ||
	    (va < hi && lo < va + VENUS_HFI_SHARED_BYTES) || (tab < hi && lo < tab + VNC_PAGE) ||
	    PAGE_SIZE != VNC_PAGE || PAGE_SHIFT != 14 || venus_nc.base || !venus_nc_detached())
		return venus_nc_fault("enter", 0);
	if (!venus_nc_frame(tab, &venus_nc.root, true) ||
	    pmap_cache_attributes(venus_nc.root) != VM_WIMG_DEFAULT) return venus_nc_fault("root", 0);
	for (unsigned i = 0; i < VNC_COUNT; i++) {
		if (!venus_nc_frame(va + i * VNC_PAGE, &venus_nc.frame[i], true) ||
		    venus_nc.frame[i] == venus_nc.root ||
		    pmap_cache_attributes(venus_nc.frame[i]) != VM_WIMG_DEFAULT)
			return venus_nc_fault("preflight", i);
		for (unsigned j = 0; j < i; j++)
			if (venus_nc.frame[i] == venus_nc.frame[j]) return venus_nc_fault("alias", i);
	}
	venus_nc.base = va;
	venus_nc.table = table;
	venus_nc.generation = venus_map.id.generation;
	darwin_cache_flush(va, va + VENUS_HFI_SHARED_BYTES);
	for (unsigned i = 0; i < VNC_COUNT; i++) {
		ppnum_t pn = venus_nc.frame[i];
		if (leaving || !venus_nc_detached() ||
		    !venus_nc_frame(va + i * VNC_PAGE, &venus_nc.frame[i], false) ||
		    pmap_cache_attributes(pn) != VM_WIMG_DEFAULT) return venus_nc_fault("changed", i);
		pmap_set_cache_attributes(pn, VM_WIMG_WCOMB);
		if (pmap_cache_attributes(pn) != VM_WIMG_WCOMB) return venus_nc_fault("set", i);
		venus_nc.changed++;
	}
	darwin_barrier();
	if (!venus_nc_verify("verify") || leaving || !venus_nc_detached()) return false;
	venus_nc.ready = true;
	say("venus-nc: entered=1 pages=%u\n", venus_nc.changed);
	return true;
}

/* venus_uc_build and venus_pool_descriptors put the root, L2 and first
 * two L3s in the same XNU page. Only inspect that known host allocation.
 * Never follow pointers from descriptors. */
static bool
venus_nc_table(const struct venus_smmu_token *t)
{
	const struct venus_smmu_reg *r = venus_map.regs;
	uint64_t ttbr = (uint64_t)r[VS_TTBR0H].live << 32 | r[VS_TTBR0L].live;
	uint64_t root = (uint64_t)venus_nc.root << 14;
	if (ttbr != (root | (uint64_t)t->bank << 48) || (r[VS_MAIR0].live & 255) != 0x44)
		return false;
	const volatile uint64_t *table = venus_nc.table;
	unsigned l2 = (VENUS_IOVA_FIRST >> 21) & 511;
	darwin_barrier();
	if (table[0] != (root + 4096 + 3) || table[512 + l2] != (root + 8192 + 3) ||
	    table[513 + l2] != (root + 12288 + 3)) return false;
	for (unsigned i = 0; i < VNC_COUNT * 4; i++) {
		uint64_t pa = ((uint64_t)venus_nc.frame[i / 4] << 14) + (i % 4) * 4096;
		if (table[1024 + i] != (pa | 0x60000000000e43ull)) return false;
	}
	return true;
}

static inline bool
venus_nc_check(const struct venus_smmu_token *t, const volatile uint32_t *uc, uint32_t bytes)
{
	if (!venus_nc.ready || leaving || !t || !t->generation || !uc ||
	    (uintptr_t)uc != venus_nc.base || bytes != VENUS_HFI_SHARED_BYTES ||
	    venus_nc.changed != VNC_COUNT ||
	    (venus_nc.owner ? (t != venus_nc.owner || t->generation != venus_nc.generation) :
	    t->generation <= venus_nc.generation) || !venus_smmu_confirm(t))
		return venus_nc_fault("owner", 0);
	if (!venus_nc_verify("active")) return false;
	if (!venus_nc_table(t) || leaving || !venus_smmu_confirm(t)) return venus_nc_fault("table", 0);
	venus_nc.owner = t;
	venus_nc.generation = t->generation;
	return true;
}

static inline bool
venus_nc_exit(void)
{
	if (!venus_nc.base) return true;
	if (!venus_nc_detached()) return venus_nc_fault("busy", 0);
	venus_nc.ready = false;
	if (!venus_nc_verify("before_restore")) return false;
	darwin_barrier();
	while (venus_nc.changed) {
		unsigned i = venus_nc.changed - 1;
		ppnum_t pn = venus_nc.frame[i];
		uintptr_t va = venus_nc.base + i * VNC_PAGE;
		if (!venus_nc_detached() || !venus_nc_frame(va, &venus_nc.frame[i], false) ||
		    pmap_cache_attributes(pn) != VM_WIMG_WCOMB) return venus_nc_fault("lost", i);
		darwin_cache_invalidate(va, va + VNC_PAGE);
		pmap_set_cache_attributes(pn, VM_WIMG_DEFAULT);
		if (pmap_cache_attributes(pn) != VM_WIMG_DEFAULT) return venus_nc_fault("restore", i);
		venus_nc.changed--;
	}
	darwin_barrier();
	if (!venus_nc_verify("restored")) return false;
	memset(&venus_nc, 0, sizeof(venus_nc));
	say("venus-nc: restored=1\n");
	return true;
}
#endif
