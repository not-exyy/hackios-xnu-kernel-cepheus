/* Host simulator only. No SCM, kernel or device access. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#define VENUS_CP_HOST_TEST 1
#define VENUS_IOVA_FIRST 0x25800000
#define VENUS_HFI_SHARED_BYTES 0x300000
#define SCM_CALL(s,n) ((uint64_t)(s) << 8 | (n))
#define SCM_FAST (1ull << 31)
#define SCM_64 (1ull << 30)
#define SCM_SIP (2ull << 24)
#define SCM_IS_CALL_AVAILABLE 0x601u
#define SCM_ONE_VALUE 1
#define SCM_GAVE_UP (-1000)
#define SCM_BUSY (-12)
#define SCM_BUSY_TRIES 3
#define SCM_BUSY_WAIT_MS 30
#define SCM_INTERRUPTED 1
#define SCM_RESUMES_MOST 4u
#define NSEC_PER_MSEC 1000000
#define PAGE_SHIFT 14
#define PAGE_SIZE (1u << PAGE_SHIFT)
#define PAGE_MASK (PAGE_SIZE-1)
#define say(...) ((void)0)
typedef uintptr_t vm_offset_t;
typedef uint32_t ppnum_t;
enum { kernel_map, KMA_ZERO = 1, KMA_KOBJECT = 2, KMA_DATA = 4,
	VM_KERN_MEMORY_IOKIT, KERN_SUCCESS = 0, VM_WIMG_DEFAULT = 2 };
#include "venus-uc.h"

static uint8_t *arena;
static const size_t base[] = {0, PAGE_SIZE, 5*PAGE_SIZE};
static const size_t bytes[] = { PAGE_SIZE, 4*PAGE_SIZE, PAGE_SIZE };
static bool leaving;
static struct {
	uint64_t pa[3];
	unsigned allocations, live, waits, queries, calls, preemptions, clean[3], invalid[3];
	int alloc_fail, bad_offset, invalid_page, wrong_cache, query_error;
	bool unavailable, exclusive, shared, interrupt, deny, timeout, busy;
	unsigned fail_at, busy_once;
} sim;

static unsigned identify(uintptr_t va)
{
	size_t i = va - (uintptr_t)arena;
	assert(i < (6*PAGE_SIZE));
	unsigned slot = i < base[1] ? 0 : i < base[2] ? 1 : 2;
	assert((sim.live & (1u << slot)) && !(slot == 1 && sim.exclusive));
	return slot;
}

static int kmem_alloc_contig(int map, vm_offset_t *ptr, size_t size, unsigned align,
    int zero, int zero2, int flags, int tag)
{
	unsigned n = sim.allocations++;
	assert(map == kernel_map && n < 3 && !zero && !zero2 && tag == VM_KERN_MEMORY_IOKIT);
	assert(size == bytes[n] && align == PAGE_MASK && flags == 7);
	if ((int)n == sim.alloc_fail) return -1;
	sim.live |= 1u << n;
	*ptr = (uintptr_t)arena + base[n];
	memset((void *)*ptr, 0, size);
	return 0;
}
static void kmem_free(int map, uintptr_t va, size_t size)
{
	unsigned n = identify(va);
	assert(!sim.shared && !sim.exclusive && map == kernel_map);
	assert(va == (uintptr_t)arena + base[n] && bytes[n] == size);
	for (size_t i = 0; i < size; i++) assert(!((uint8_t *)va)[i]);
	sim.live &= ~(1u << n);
}
static uint64_t kvtophys(uintptr_t va)
{
	unsigned n = identify(va);
	size_t offset = va - (uintptr_t)arena;
	return sim.pa[n] + offset - base[n] + ((int)offset == sim.bad_offset ? 4096 : 0);
}
static bool pmap_valid_page(ppnum_t pn) { return (int)pn != sim.invalid_page; }
static unsigned pmap_cache_attributes(ppnum_t pn)
{
	return (int)pn == sim.wrong_cache ? 6 : VM_WIMG_DEFAULT;
}
static void darwin_cache_flush(uintptr_t va, uintptr_t end)
{
	unsigned n = identify(va);
	assert(va == (uintptr_t)arena + base[n] && end-va == bytes[n]);
	sim.clean[n]++;
}
static void darwin_cache_invalidate(uintptr_t va, uintptr_t end)
{
	unsigned n = identify(va);
	assert(!sim.exclusive && !sim.shared && end-va == bytes[n]);
	sim.invalid[n]++;
}
static void darwin_barrier(void) {}
static void delay_for_interval(unsigned a, unsigned b)
{
	assert(a == 30 && b == 1000000);
	sim.waits++;
}
static int darwin_scm_call(uint64_t fn, uint64_t spec, uint64_t arg, uint64_t b,
    uint64_t c, uint64_t *answer)
{
	assert(fn == 0xc2000601 && spec == 1 && arg == 0x02000c16 && !b && !c);
	sim.queries++;
	*answer = !sim.unavailable;
	return sim.query_error;
}
static int venus_cp_mock_smc(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t *, uint64_t *);

#include "venus-cp-lease.h"

/* Verify raw bytes independently of the driver's struct layout. */
static int venus_cp_mock_smc(uint64_t fn, uint64_t spec, uint64_t first, uint64_t second,
    uint64_t third, uint64_t x5, uint64_t *session, uint64_t *answer)
{
	assert(sim.live == 7 && sim.queries == 1 && sim.clean[0] && sim.clean[1] && sim.clean[2]);
	assert(spec == 0x1117 && first == sim.pa[2] && second == 16 &&
	    third == first+64 && x5 == first+192);
	assert(fn == (*session ? 1 : 0x42000c16));
	if (sim.interrupt && !*session) {
		*session = 0x1234567800000001ull;
		sim.preemptions++;
		return SCM_INTERRUPTED;
	}
	if (sim.interrupt) assert(*session == 0x1234567800000001ull);
	uint64_t w[31];
	memcpy(w, arena + base[2], sizeof(w));
	bool table = w[0] == sim.pa[0];
	bool grant = table ? !sim.shared : !sim.exclusive;
	assert(w[0] == sim.pa[table ? 0 : 1] && w[1] == bytes[table ? 0 : 1]);
	assert(w[8] == (grant ? 3 : table ? 0x0000000b00000003ull : 11));
	assert(w[16] == (!grant ? 0x700000003ull : table ? 0x600000003ull : 0x60000000bull));
	assert(w[19] == (grant && table ? 0x40000000bull : 0ull));
	assert(w[24] == (!grant && table ? 8 : 4) && w[25] == first+128 &&
	    w[26] == (grant && table ? 48 : 24));
	for (unsigned i = 2; i < 31; i++) {
		if (i == 8 || i == 16 || i == 19 || (i >= 24 && i <= 26)) continue;
		assert(!w[i]);
	}
	if (sim.busy_once) {
		sim.busy_once--;
		return SCM_BUSY;
	}
	if (sim.calls+1 == sim.fail_at) {
		if (sim.busy) return SCM_BUSY;
		if (sim.timeout) { *session = 2; return SCM_INTERRUPTED; }
		sim.calls++;
		*answer = 7;
		return sim.deny ? 0 : -5;
	}
	sim.calls++;
	if (table) {
		assert(!sim.exclusive);
		sim.shared = grant;
	} else {
		assert(sim.shared);
		sim.exclusive = grant;
		/* Even accidental direct CPU reads/writes must fault under test. */
		assert(!mprotect(arena + base[1], bytes[1], grant ? PROT_NONE : PROT_READ | PROT_WRITE));
	}
	*answer = 0;
	return 0;
}

static struct venus_cp_lease lease;
static void reset(void)
{
	/* A fresh model boot also discards any previous quarantined lease. */
	assert(!mprotect(arena + base[1], bytes[1], PROT_READ | PROT_WRITE));
	memset(&venus_cp_hold, 0, sizeof(venus_cp_hold));
	memset(&lease, 0, sizeof(lease));
	memset(&sim, 0, sizeof(sim));
	sim.pa[0] = 0x120000000ull;
	sim.pa[1] = 0x130000000ull;
	sim.pa[2] = 0x140000000ull;
	sim.alloc_fail = sim.bad_offset = sim.invalid_page = sim.wrong_cache = -1;
	leaving = false;
}

int main(void)
{
	(void)venus_uc_build;
	arena = aligned_alloc(PAGE_SIZE, 6*PAGE_SIZE);
	assert(arena);
	reset();
	assert(!venus_cp_alloc(NULL) && !venus_cp_assign(NULL) && !venus_cp_free(NULL));
	assert(venus_cp_free(&lease) && !venus_cp_assign(&lease));
	leaving = true;
	assert(!venus_cp_alloc(&lease));
	for (int i = 0; i < 3; i++) {
		reset();
		sim.alloc_fail = i;
		assert(!venus_cp_alloc(&lease) && !sim.live && venus_cp_free(&lease));
		const uint64_t invalid[] = {0, 0x98001000u, 1ull<<36, 0x97600000u};
		for (unsigned j = 0; j < 4; j++) {
			reset();
			sim.pa[i] = invalid[j];
			assert(!venus_cp_alloc(&lease) && !sim.live);
		}
	}
	for (int i = 4096; i < (int)(6*PAGE_SIZE); i += 4096) {
		reset();
		sim.bad_offset = i;
		assert(!venus_cp_alloc(&lease) && !sim.live);
	}
	reset();
	sim.pa[2] = sim.pa[1] + PAGE_SIZE;
	assert(!venus_cp_alloc(&lease) && !sim.live);
	reset();
	sim.pa[1] = 0x97600000 - PAGE_SIZE;
	assert(!venus_cp_alloc(&lease) && !sim.live);
	reset();
	sim.wrong_cache = (int)(sim.pa[1] >> 14) + 2;
	assert(!venus_cp_alloc(&lease) && !sim.live);
	reset();
	sim.invalid_page = (int)(sim.pa[1] >> 14) + 3;
	assert(!venus_cp_alloc(&lease) && !sim.live);
	reset();
	assert(venus_cp_alloc(&lease) && !venus_cp_alloc(&lease));
	struct venus_cp_lease copy = lease;
	assert(!venus_cp_assign(&copy) && !venus_cp_free(&copy));
	lease.data_pa = sim.pa[0];
	assert(!venus_cp_assign(&lease) && !venus_cp_free(&lease) && !sim.queries);
	lease = copy;
	sim.unavailable = true;
	assert(!venus_cp_assign(&lease) && !sim.calls && venus_cp_free(&lease) && !sim.live);
	reset();
	assert(venus_cp_alloc(&lease));
	sim.query_error = SCM_GAVE_UP;
	assert(!venus_cp_assign(&lease) && lease.uncertain && !venus_cp_free(&lease) && sim.live == 7);
	reset();
	assert(venus_cp_alloc(&lease));
	memset((void *)lease.table, 0xa5, PAGE_SIZE);
	sim.interrupt = true;
	sim.busy_once = 1;
	assert(venus_cp_assign(&lease) && sim.exclusive && sim.shared && sim.waits == 1);
	assert(!venus_cp_assign(&lease));
	leaving = true;
	assert(venus_cp_free(&lease) && !sim.live && sim.calls == 4 && sim.preemptions == 5);
	assert(venus_cp_free(&lease) && !lease.table && !lease.data_pa && !lease.table_pa);
	for (unsigned i = 0; i < 3; i++) assert(sim.invalid[i] == 1);
	for (unsigned i = 1; i <= 4; i++) {
		reset();
		sim.fail_at = i;
		sim.busy = true;
		assert(venus_cp_alloc(&lease));
		assert(venus_cp_assign(&lease) == (i > 2));
		if (i > 2) assert(!venus_cp_free(&lease));
		assert(!lease.uncertain && sim.live == 7 && sim.waits == SCM_BUSY_TRIES-1);
		sim.fail_at = 0;
		assert(venus_cp_free(&lease) && !sim.live);
		for (unsigned kind = 0; kind < 3; kind++) {
			reset();
			sim.fail_at = i;
			sim.deny = kind == 1;
			sim.timeout = kind == 2;
			assert(venus_cp_alloc(&lease));
			assert(venus_cp_assign(&lease) == (i > 2));
			assert(!venus_cp_free(&lease) && lease.uncertain);
			unsigned calls = sim.calls;
			lease.uncertain = false; /* cannot forge ownership */
			assert(!venus_cp_free(&lease) && !venus_cp_assign(&lease));
			assert(sim.calls == calls && sim.live == 7 && !sim.invalid[0] && !sim.invalid[1]);
		}
	}
	reset();
	free(arena);
	puts("venus-cp-lease: SCM ABI, ownership, failure and quarantine checks passed");
	return 0;
}
