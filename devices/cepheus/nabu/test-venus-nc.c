/* Host model. No real cache, MMIO or translation changes. Exercises the
 * actual venus_uc_build with a noncontiguous 16 KiB XNU frame per page. */
#ifdef NDEBUG
#error "Run with assertions enabled"
#endif
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "venus-session.h"
#include "venus-uc.h"

typedef uint32_t ppnum_t;
typedef uintptr_t vm_offset_t;
enum { PAGE_SIZE = 16384, PAGE_SHIFT = 14, VM_WIMG_WCOMB = 6, VM_WIMG_DEFAULT = 2,
       VS_TTBR0L, VS_TTBR0H, VS_MAIR0 };
struct venus_smmu_token { uint64_t generation; uint32_t slot, bank; };
struct venus_smmu_reg { uint32_t live; };
static struct {
	struct venus_smmu_token id;
	struct venus_smmu_reg regs[VS_MAIR0 + 1];
	const struct venus_smmu_token *owner;
	bool active, sync_needed;
} venus_map;
static bool leaving, stale;
static const void *venus_pas_owner;
static bool venus_smmu_confirm(const struct venus_smmu_token *t)
{
	return !stale && venus_map.active && venus_map.owner == t &&
	    t->generation == venus_map.id.generation && t->bank == venus_map.id.bank;
}
static uint64_t kvtophys(vm_offset_t);
static bool pmap_valid_page(ppnum_t);
static void darwin_cache_flush(uintptr_t, uintptr_t);
static void darwin_cache_invalidate(uintptr_t, uintptr_t);
static void darwin_barrier(void) {}
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
#include "venus-nc.h"

static uint8_t arena[VENUS_HFI_SHARED_BYTES + 2 * PAGE_SIZE];
static uint8_t *uc;
static uint64_t *table;
static uintptr_t bad_va;
static uint64_t bad_pa;
static uint64_t const root = 0x107000000ull;
static uint64_t const phys = 0x200000000ull;
static ppnum_t invalid;
static unsigned cache[VNC_COUNT], calls, fail, transitions, flushes, invalidates;
static struct venus_smmu_token token;

static uint64_t kvtophys(vm_offset_t va)
{
	if (va == bad_va) return bad_pa;
	if (va >= (uintptr_t)table && va - (uintptr_t)table < PAGE_SIZE)
		return root + va - (uintptr_t)table;
	assert(va >= (uintptr_t)uc && va - (uintptr_t)uc < VENUS_HFI_SHARED_BYTES);
	uintptr_t off = va - (uintptr_t)uc;
	return phys + off / PAGE_SIZE * 3 * PAGE_SIZE + off % PAGE_SIZE;
}
static bool pmap_valid_page(ppnum_t pn) { return pn && pn != invalid; }
static unsigned page_index(ppnum_t pn)
{
	unsigned n = pn - (phys >> PAGE_SHIFT);
	assert(n % 3 == 0 && n / 3 < VNC_COUNT);
	return n / 3;
}
unsigned int pmap_cache_attributes(ppnum_t pn)
{
	if (pn == root >> PAGE_SHIFT) return VM_WIMG_DEFAULT;
	return cache[page_index(pn)];
}
void pmap_set_cache_attributes(ppnum_t pn, unsigned attr)
{
	unsigned i = page_index(pn);
	assert(!venus_map.owner && !venus_pas_owner && !venus_map.active && !venus_map.sync_needed);
	assert(attr != cache[i] && flushes == 1);
	assert((attr == VM_WIMG_WCOMB && i == transitions) ||
	    (attr == VM_WIMG_DEFAULT && i + 1 == transitions));
	if (++calls == fail) return;
	if (attr == VM_WIMG_WCOMB) transitions++;
	else transitions--;
	cache[i] = attr;
}
static void darwin_cache_flush(uintptr_t a, uintptr_t b)
{
	assert(a == (uintptr_t)uc && b == a + VENUS_HFI_SHARED_BYTES && !calls && !transitions);
	flushes++;
}
static void darwin_cache_invalidate(uintptr_t a, uintptr_t b)
{
	assert(transitions && b == (uintptr_t)uc + transitions * PAGE_SIZE && a + PAGE_SIZE == b);
	invalidates++;
}
static void clear(void)
{
	assert(!venus_nc.base && !transitions && !venus_map.owner && !venus_pas_owner);
	for (unsigned i = 0; i < VNC_COUNT; i++) cache[i] = VM_WIMG_DEFAULT;
	flushes = invalidates = calls = fail = 0;
	bad_va = bad_pa = invalid = 0;
	leaving = stale = false;
}
static void attach(void)
{
	memset(table, 0, VENUS_UC_TABLE_BYTES);
	assert(venus_uc_build(table, uc, kvtophys) == 768);
	token = (struct venus_smmu_token){venus_map.id.generation+1, 42, 9};
	venus_map.id = token;
	venus_map.owner = &token;
	venus_map.active = venus_map.sync_needed = true;
	venus_map.regs[VS_TTBR0L].live = (uint32_t)root;
	venus_map.regs[VS_TTBR0H].live = (uint32_t)(root >> 32) | (token.bank << 16);
	venus_map.regs[VS_MAIR0].live = 0xf404ff44;
}
static bool check(void)
{
	return venus_nc_check(&token, (const volatile uint32_t *)uc, VENUS_HFI_SHARED_BYTES);
}
static void refused(void)
{
	assert(!venus_nc_enter(uc, table) && venus_nc_exit() && !calls && !flushes);
}
#define BAD_ACTIVE(field, bad) do { __typeof__(field) saved = field; field = bad; \
	assert(!check() && !venus_nc_exit() && calls == VNC_COUNT); field = saved; } while (0)

int main(void)
{
	uc = (uint8_t *)(((uintptr_t)arena + PAGE_SIZE-1) & ~(uintptr_t)(PAGE_SIZE-1));
	table = (uint64_t *)(uc + VENUS_HFI_SHARED_BYTES);
	clear();
	assert(!check() && venus_nc_exit());
	assert(!venus_nc_enter(NULL, table) && !venus_nc_enter(uc, NULL));
	assert(!venus_nc_enter(uc + 1, table) && !venus_nc_enter(uc, table + 1));
	assert(!venus_nc_enter(uc, (uint64_t *)uc) &&
	    !venus_nc_enter((uint8_t *)(UINTPTR_MAX - PAGE_SIZE + 1), table));
	leaving = true; refused(); clear();
	venus_pas_owner = &token; refused(); venus_pas_owner = NULL;
	venus_map.sync_needed = true; refused(); venus_map.sync_needed = false;
	bad_va = (uintptr_t)uc; bad_pa = 0x97600000; refused();
	bad_pa = 1ull << 36; refused();
	bad_pa = root; refused();
	bad_va = (uintptr_t)uc + 8192; bad_pa = phys + 4096; refused();
	bad_va = (uintptr_t)table; bad_pa = 0; refused(); clear();
	invalid = root >> PAGE_SHIFT; refused();
	invalid = (phys >> PAGE_SHIFT) + 3 * (VNC_COUNT - 1); refused(); clear();
	cache[VNC_COUNT - 1] = VM_WIMG_WCOMB; refused(); clear();

	/* A dropped set at any page must permit undo of the changed prefix.
	 * A dropped restore is retried at the same page, including on exit. */
	for (unsigned i = 1; i <= 2 * VNC_COUNT; i++) {
		clear();
		fail = i;
		assert(venus_nc_enter(uc, table) == (i > VNC_COUNT));
		assert(!venus_nc_enter(uc, table));
		assert(venus_nc_exit() == (i <= VNC_COUNT));
		assert(venus_nc_exit() && !venus_nc.base && !transitions);
		assert(invalidates == (i > VNC_COUNT ? VNC_COUNT + 1 : i - 1));
		for (unsigned j = 0; j < VNC_COUNT; j++) assert(cache[j] == VM_WIMG_DEFAULT);
	}
	clear();
	assert(venus_nc_enter(uc, table) && !check());
	attach();
	assert(check() && !venus_nc_exit() && calls == VNC_COUNT);
	assert(!venus_nc_check(&token, (const uint32_t *)table, VENUS_HFI_SHARED_BYTES));
	assert(!venus_nc_check(&token, (const uint32_t *)uc, VENUS_HFI_SHARED_BYTES - 1));
	struct venus_smmu_token copy = token;
	assert(!venus_nc_check(&copy, (const uint32_t *)uc, VENUS_HFI_SHARED_BYTES));
	BAD_ACTIVE(stale, true);
	BAD_ACTIVE(leaving, true);
	BAD_ACTIVE(token.generation, 0);
	BAD_ACTIVE(venus_map.regs[VS_TTBR0H].live, 0);
	BAD_ACTIVE(venus_map.regs[VS_TTBR0L].live, 1);
	BAD_ACTIVE(venus_map.regs[VS_MAIR0].live, 0xff);
	BAD_ACTIVE(table[0], 0);
	BAD_ACTIVE(table[512 + ((VENUS_IOVA_FIRST >> 21) & 511)], 0);
	BAD_ACTIVE(table[513 + ((VENUS_IOVA_FIRST >> 21) & 511)], 0);
	BAD_ACTIVE(table[1024], table[1025]);
	BAD_ACTIVE(table[1024+767], table[1024+767] ^ 4);
	BAD_ACTIVE(cache[23], VM_WIMG_DEFAULT);
	BAD_ACTIVE(bad_va, (uintptr_t)uc + 4096);
	BAD_ACTIVE(bad_va, (uintptr_t)table + 8192);
	assert(check());
	token.generation++; venus_map.id.generation++;
	assert(!check());
	venus_map.active = false; venus_map.owner = NULL;
	assert(!venus_nc_exit());
	venus_map.sync_needed = false;
	venus_pas_owner = &token;
	assert(!venus_nc_exit()); venus_pas_owner = NULL;
	cache[5] = 9;
	assert(!venus_nc_exit() && calls == VNC_COUNT);
	cache[5] = VM_WIMG_WCOMB;
	bad_va = (uintptr_t)uc + 4096; bad_pa = phys + PAGE_SIZE;
	assert(!venus_nc_exit() && calls == VNC_COUNT);
	bad_va = 0; leaving = true;
	assert(venus_nc_exit() && !transitions && invalidates == VNC_COUNT && venus_nc_exit());
	puts("Venus NC: managed frames, live SMMU, 384 dropped transitions and teardown passed");
	return 0;
}
