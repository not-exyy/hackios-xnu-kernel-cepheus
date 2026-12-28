/* Host-only transaction tests. No board code or real SMC instruction. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VENUS_PAS_HOST_TEST 1
#define CEPH_VENUS_PIL_BASE 0x97600000u
#define CEPH_VENUS_PIL_BYTES 0x500000u
#define CEPH_VENUS_PAS 9u
#define VENUS_IOVA_FIRST 0x25800000u
#define SCM_CALL(s, n) ((uint64_t)(s) << 8 | (n))
#define SCM_FAST (1ull << 31)
#define SCM_64 (1ull << 30)
#define SCM_SIP (2ull << 24)
#define SCM_IS_CALL_AVAILABLE 0x601u
#define SCM_PAS_INIT_IMAGE 0x201u
#define SCM_PAS_MEM_SETUP 0x202u
#define SCM_PAS_AUTH_AND_RESET 0x205u
#define SCM_PAS_SHUTDOWN 0x206u
#define SCM_PAS_IS_SUPPORTED 0x207u
#define SCM_ONE_VALUE 1
#define SCM_THREE_VALUES 3
#define SCM_VALUE_AND_BUFFER 130
#define SCM_GAVE_UP (-1000)
#define SCM_BUSY (-12)
#define SCM_BUSY_TRIES 20
#define SCM_BUSY_WAIT_MS 30
#define NSEC_PER_MSEC 1000000
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef unsigned ppnum_t;
#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#define PAGE_SIZE (1u << PAGE_SHIFT)
#define PAGE_MASK (PAGE_SIZE - 1)
#define round_page(x) (((x) + PAGE_MASK) & ~PAGE_MASK)
enum { kernel_map, KMA_ZERO = 1, KMA_KOBJECT = 2, KMA_DATA = 4,
	VM_KERN_MEMORY_IOKIT, KERN_SUCCESS = 0, VM_WIMG_WCOMB };

static uint32_t storage[CEPH_VENUS_PIL_BYTES / 4], dram[CEPH_VENUS_PIL_BYTES / 4];
static uint8_t meta[round_page(7020u)], mdt[7020];
static struct {
	unsigned allocated, calls, checks, maps, unmaps, clean, invalidate, shutdown, protects, waits;
	unsigned fault, unavailable, bad_page, alloc_fail;
	int error, stop_error;
	uint64_t meta_pa, bad_answer, stop_answer;
	bool corrupt, fragmentation, map_fail, bad_stage, busy, bad_fw;
} sim;

static bool pmap_valid_page(ppnum_t page)
{
	assert(page >= CEPH_VENUS_PIL_BASE >> PAGE_SHIFT);
	assert(page < (CEPH_VENUS_PIL_BASE + CEPH_VENUS_PIL_BYTES) >> PAGE_SHIFT);
	return page == sim.bad_page;
}
static void delay_for_interval(unsigned a, unsigned b)
{
	assert(a == 30 && b == 1000000);
	sim.waits++;
}
static int kmem_alloc(int map, vm_offset_t *ptr, size_t size, int flags, int tag)
{
	assert(!sim.allocated && map == kernel_map && flags == 7 && tag == VM_KERN_MEMORY_IOKIT);
	assert(size == sizeof(storage));
	if (sim.alloc_fail == 1) return -1;
	sim.allocated = 1;
	memset(storage, 0, size);
	*ptr = (uintptr_t)storage;
	return 0;
}
static int kmem_alloc_contig(int map, vm_offset_t *ptr, size_t size, unsigned align,
    int zero, int zero2, int flags, int tag)
{
	assert(sim.allocated == 1 && map == kernel_map && flags == 7 && tag == VM_KERN_MEMORY_IOKIT);
	assert(!zero && !zero2 && align == PAGE_MASK && size == sizeof(meta));
	if (sim.alloc_fail == 2) return -1;
	sim.allocated |= 2;
	*ptr = (uintptr_t)meta;
	return 0;
}
static void kmem_free(int map, uintptr_t ptr, size_t size)
{
	assert(map == kernel_map);
	unsigned bit = ptr == (uintptr_t)storage ? 1 : 2;
	assert((sim.allocated & bit) && (bit == 1 ? size == sizeof(storage) :
	    (ptr == (uintptr_t)meta && size == sizeof(meta) && sim.invalidate == 1)));
	sim.allocated &= ~bit;
}
static uint64_t kvtophys(uintptr_t va)
{
	size_t off = va - (uintptr_t)meta;
	assert(off < sizeof(meta));
	return sim.meta_pa + off + (off && sim.fragmentation ? PAGE_SIZE : 0);
}
static const uint8_t *darwin_wifi_file(const char *name, uint64_t *bytes)
{
	assert(!strcmp(name, "venus.mdt"));
	*bytes = sizeof(mdt);
	return sim.bad_fw ? NULL : mdt;
}
static bool venus_stage_image(uint8_t *dst, uint32_t *total)
{
	assert(dst == (void *)storage);
	if (sim.bad_stage) return false;
	dst[0] = 0xa5;
	dst[0x4ff01f] = 0x33;
	*total = 1099864;
	return true;
}
static void darwin_cache_flush(uintptr_t start, uintptr_t end)
{
	assert(start == (uintptr_t)meta && end - start == sizeof(meta));
	assert(!memcmp(meta, mdt, sizeof(mdt)));
	sim.clean++;
}
static void darwin_cache_invalidate(uintptr_t start, uintptr_t end)
{
	assert(start == (uintptr_t)meta && end - start == sizeof(meta));
	sim.invalidate++;
}
static uintptr_t ml_io_map_unmappable(uint64_t pa, size_t len, unsigned flags)
{
	assert(sim.calls == 2 && pa == 0x97600000 && len == sizeof(dram) && flags == VM_WIMG_WCOMB);
	sim.maps++;
	return sim.map_fail ? 0 : (uintptr_t)dram;
}
static void darwin_barrier(void)
{
	if (sim.corrupt) dram[sizeof(dram)/4 - 1] = 1;
}
static void ml_io_unmap(uintptr_t va, size_t size)
{
	assert(sim.maps == 1 && va == (uintptr_t)dram && size == sizeof(dram));
	sim.unmaps++;
}
static int darwin_scm_call(uint64_t fn, uint64_t spec, uint64_t arg, uint64_t b, uint64_t c, uint64_t *answer)
{
	assert((fn & (SCM_SIP | SCM_64)) == (SCM_SIP | SCM_64));
	if (fn == (SCM_SIP | SCM_64 | SCM_FAST | SCM_IS_CALL_AVAILABLE)) {
		const unsigned ids[] = {0x201, 0x202, 0x205, 0x206, 0xc08};
		assert(sim.checks < 5 && arg == (SCM_SIP | ids[sim.checks]));
		assert(!b && !c && spec == 1 && !sim.calls);
		*answer = ++sim.checks != sim.unavailable;
		return 0;
	}
	fn ^= SCM_SIP | SCM_64;
	assert(sim.checks == 5 && arg == 9);
	sim.calls++;
	switch (fn) {
	case 0x201: assert(sim.calls == 1 && b == sim.meta_pa && !c && spec == 130 && sim.clean == 1); break;
	case 0x202: assert(sim.calls == 2 && b == 0x97600000 && c == 0x500000 && spec == 3 && !sim.maps); break;
	case 0x205:
		assert(sim.calls == 3 && !b && !c && spec == 1 && sim.unmaps == 1);
		assert(!memcmp(storage, dram, sizeof(dram)));
		break;
	case 0x206:
		assert(sim.calls >= 3 && !b && !c && spec == 1);
		sim.shutdown++;
		*answer = sim.stop_answer;
		return sim.stop_error;
	default: assert(0);
	}
	*answer = sim.fault == fn ? sim.bad_answer : 0;
	return sim.fault == fn ? sim.error : 0;
}
static int venus_pas_protect_once(uint64_t *answer)
{
	assert(sim.calls == 3 && !sim.shutdown);
	sim.protects++;
	if (sim.busy) return SCM_BUSY;
	*answer = sim.fault == 0xc08 ? sim.bad_answer : 0;
	return sim.fault == 0xc08 ? sim.error : 0;
}
#include "venus-pas.h"

static struct venus_pas p;
static struct venus_pas_lease l;
static void reset(void)
{
	venus_pas_owner = NULL; /* Simulate a fresh boot for each fault injection. */
	memset(&sim, 0, sizeof(sim));
	sim.meta_pa = 0x102000000ull;
	mdt[sizeof(mdt)-1] = 0xc1;
	l = (struct venus_pas_lease){ 0x97600000, 0x500000, true, true, true, true, true, true, true };
	p = (struct venus_pas){ 0 };
}
static void blocked(void)
{
	assert(!venus_pas_start(&p, &l) && venus_pas_idle(&p));
	assert(!sim.allocated && !sim.shutdown && !sim.maps);
}
int main(void)
{
	reset();
	assert(!venus_pas_start(NULL, &l) && !venus_pas_start(&p, NULL) && !venus_pas_stop(NULL));
	assert(venus_pas_stop(&p) && !sim.calls);
	l.base++; blocked(); l.base--;
	l.bytes--; blocked(); l.bytes++;
	bool *requirements[] = { &l.rx2_reserved, &l.pas_exclusive, &l.power_ready, &l.pil_bw,
	    &l.crypto_bw, &l.smmu_ready, &l.cp_ranges_verified };
	for (unsigned i = 0; i < sizeof(requirements)/sizeof(*requirements); i++) {
		*requirements[i] = false; blocked(); *requirements[i] = true;
	}
	sim.bad_page = (0x97b00000u >> PAGE_SHIFT) - 1; blocked();
	assert(!sim.checks);
	for (unsigned i = 1; i <= 5; i++) {
		reset(); sim.unavailable = i; blocked(); assert(sim.checks == i && !sim.calls);
	}
	reset(); sim.bad_fw = true; blocked();
	reset(); sim.bad_stage = true; blocked();
	reset(); sim.alloc_fail = 1; blocked();
	reset(); sim.alloc_fail = 2; blocked();
	reset(); sim.meta_pa = 0; blocked();
	reset(); sim.meta_pa++; blocked();
	reset(); sim.meta_pa = 0x97604000; blocked();
	reset(); sim.meta_pa = 1ull << 36; blocked();
	if (PAGE_SIZE < sizeof(mdt)) { reset(); sim.fragmentation = true; blocked(); }
	const unsigned faults[] = { 0x201, 0x202, 0x205, 0xc08 };
	for (unsigned i = 0; i < 4; i++) {
		for (unsigned j = 0; j < 3; j++) {
			reset();
			sim.fault = faults[i];
			sim.error = j == 0 ? -1 : j == 2 ? SCM_GAVE_UP : 0;
			sim.bad_answer = j == 1 ? 2 : 0;
			assert(!venus_pas_start(&p, &l) && p.operation == faults[i]);
			assert(sim.maps == (i >= 2) && sim.unmaps == sim.maps && sim.protects == (i == 3));
			assert(sim.shutdown == (i >= 1 && j != 2));
			assert(sim.allocated == (j == 2 ? 2u : 0u));
			if (j == 2) {
				assert(!venus_pas_idle(&p) && !venus_pas_stop(&p) && !venus_pas_start(&p, &l));
				assert(!sim.shutdown);
			} else assert(venus_pas_idle(&p));
		}
	}
	reset(); sim.map_fail = true;
	assert(!venus_pas_start(&p, &l) && venus_pas_idle(&p) && sim.shutdown && !sim.unmaps && !sim.allocated);
	reset(); sim.corrupt = true;
	assert(!venus_pas_start(&p, &l) && venus_pas_idle(&p) && sim.shutdown && sim.unmaps && !sim.protects);
	reset(); sim.busy = true;
	assert(!venus_pas_start(&p, &l) && sim.protects == 20 && sim.waits == 19 && sim.shutdown);
	reset(); sim.fault = 0x205; sim.bad_answer = 1; sim.stop_error = -1;
	assert(!venus_pas_start(&p, &l) && !venus_pas_idle(&p) && p.shutdown_status == -1);
	assert(!venus_pas_start(&p, &l) && sim.allocated == 2);
	sim.stop_error = 0; assert(venus_pas_stop(&p) && sim.shutdown == 2 && !sim.allocated);
	reset(); memset(dram, 0xee, sizeof(dram));
	assert(venus_pas_start(&p, &l) && !venus_pas_idle(&p) && !sim.allocated && sim.protects == 1);
	assert(!venus_pas_start(&p, &l) && !sim.shutdown);
	struct venus_pas other = {0};
	assert(!venus_pas_start(&other, &l) && !venus_pas_stop(&other));
	other = p;
	assert(!venus_pas_stop(&other) && !sim.shutdown);
	sim.stop_answer = 1;
	assert(!venus_pas_stop(&p) && !venus_pas_idle(&p));
	sim.stop_answer = 0;
	assert(venus_pas_stop(&p) && venus_pas_idle(&p) && venus_pas_stop(&p) && sim.shutdown == 2);
	reset(); assert(venus_pas_start(&p, &l)); sim.stop_error = SCM_GAVE_UP;
	assert(!venus_pas_stop(&p) && !venus_pas_stop(&p) && sim.shutdown == 1 && !venus_pas_idle(&p));
	printf("Venus PAS 9 host model passed, page size %u, no hardware SCM or DMA\n", PAGE_SIZE);
}
