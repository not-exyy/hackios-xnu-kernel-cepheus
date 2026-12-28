/* macOS, with venus-hfi.c. Two distinct RAM images model non-coherent DMA.
 * No driver-side write is visible to the peer without a cache operation. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "venus-session.h"

typedef uintptr_t vm_offset_t;
enum { PAGE_SIZE = 16384, VM_WIMG_IO = 7 };
static bool leaving;
struct venus_smmu_token { uint64_t generation; };
static struct venus_smmu_token token = {42};
static bool valid = true;
static bool venus_smmu_confirm(const struct venus_smmu_token *t) { return valid && t == &token; }
static uint64_t clock_us;
static uint64_t now_us(void) { return clock_us; }
static void sleep_us(uint32_t);
static void darwin_barrier(void) {}
static vm_offset_t ml_io_map_unmappable(uintptr_t, size_t, unsigned);
static void ml_io_unmap(vm_offset_t, size_t);
static void darwin_cache_flush(uintptr_t, uintptr_t);
static void darwin_cache_invalidate(uintptr_t, uintptr_t);
static uint32_t rd(vm_offset_t);
static void wr(vm_offset_t, uint32_t);
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
#include "venus-boot.h"

static uint32_t raw[(VENUS_HFI_SHARED_BYTES + PAGE_SIZE) / 4];
static uint32_t *host;
static uint32_t peer[VENUS_HFI_SHARED_BYTES / 4], regs[3][PAGE_SIZE / 4];
static struct venus_boot b;
static unsigned maps, writes, irqs, flushes, tick;
static bool powered, running;
static unsigned defer_clear, restore_waits;
enum scenario {
	GOOD, INVALID_MAP, MASK_FAIL, INIT_TIMEOUT, BAD_UC, CPU_BUSY, NO_REPLY, WDT, MMIO_FAIL,
	BAD_SIZE, MALFORMED, ERROR, NO_AVC, STALE, NO_READ, NO_IRQ, BAD_SMMU, DUPLICATE,
	BAD_DBG, REWIND, LOST_MASK, WDT_SFR, EVENT_ERROR, REVOKED, MAX_CASE
};
static enum scenario mode;

static vm_offset_t ml_io_map_unmappable(uintptr_t pa, size_t len, unsigned attr)
{
	assert(powered && len == PAGE_SIZE && attr == VM_WIMG_IO);
	unsigned i = pa == 0x0aad0000 ? 0 : pa == 0x0aadc000 ? 1 : 2;
	assert(i != 2 || pa == 0x0aae0000);
	if (mode == INVALID_MAP && i == 1) return 0;
	assert(!(maps & (1u << i)));
	maps |= 1u << i;
	return (vm_offset_t)regs[i];
}
static void ml_io_unmap(vm_offset_t va, size_t len)
{
	assert(!running && len == PAGE_SIZE);
	unsigned i = (unsigned)((va - (vm_offset_t)regs) / PAGE_SIZE);
	assert(i < 3 && (maps & (1u << i)));
	maps &= ~(1u << i);
}
static uint32_t rd(vm_offset_t a)
{
	assert(powered && maps == 7 && a >= (vm_offset_t)regs && a - (vm_offset_t)regs < sizeof(regs));
	assert(running || a >= (vm_offset_t)regs[2]);
	return *(uint32_t *)a;
}
#define CS(off) regs[0][(off) / 4]
#define WR(off) regs[2][(off) / 4]
static void wr(vm_offset_t a, uint32_t value)
{
	(void)rd(a);
	writes++;
	if ((mode == MASK_FAIL && a == b.wrapper + VB_MASK && value != 2) ||
	    (mode == MMIO_FAIL && a == b.cs + VB_TABLE)) return;
	if (a == b.wrapper + VB_CLEAR) {
		if (defer_clear) {
			defer_clear--;
			return;
		}
		WR(VB_IRQ) &= ~value;
		return;
	}
	*(uint32_t *)a = value;
	if (a == b.cs + 0x2048) {
		assert(!irqs && value == 1 && peer[85] == 0 && peer[114] == 12 && peer[115] == 0x10001);
		assert(CS(0x2064) == 0x25800000 && CS(0x2068) == 0x300000 && CS(0x2050) == 1);
		assert(CS(0x2054) == 0x25800000 && CS(0x205c) == 0x25afe000 && !CS(0x2060));
		assert(CS(0x2034) == 0x25800000 && CS(0x2038) == 0x25800000 && CS(0x203c) == 0x300000);
		assert(peer[0x2fe000/4] == 4096 && WR(0x10) == 0x16 && !WR(0x2000) && !WR(0x2010));
	}
	if (a == b.ic + 0x3018) {
		assert(!irqs++ && value == 0x8000 && CS(0x204c) == 1 && peer[84] == 0 && peer[85] == 3);
		assert(peer[114] == 12 && peer[115] == 0x10001 && peer[116] == 1);
		assert(peer[113] == 7); /* DBG index shares CMD payload line */
	}
}
static void copy_cache(uintptr_t start, uintptr_t end, bool flush)
{
	uintptr_t base = (uintptr_t)host;
	assert(start < end && start >= base && end <= base + VENUS_HFI_SHARED_BYTES);
	uintptr_t lo = (start - base) & ~(uintptr_t)63, hi = (end - base + 63) & ~(uintptr_t)63;
	if (flush) {
		assert(!running || (lo == 320 && hi == 384));
		flushes++;
	}
	memcpy((flush ? peer : host) + lo/4, (flush ? host : peer) + lo/4, hi - lo);
}
static void darwin_cache_flush(uintptr_t start, uintptr_t end) { copy_cache(start, end, true); }
static void darwin_cache_invalidate(uintptr_t start, uintptr_t end) { copy_cache(start, end, false); }

static void sleep_us(uint32_t us)
{
	if (!running) {
		assert(us == 50 && maps == 7);
		restore_waits++;
		return;
	}
	assert(CS(0x2048) == 1);
	clock_us += us;
	tick++;
	if (tick == 2) {
		if (mode == INIT_TIMEOUT) return;
		CS(0x204c) = mode == BAD_UC ? 4 : 1;
		if (mode == STALE) peer[99] = 7;
		if (mode == BAD_SMMU) valid = false;
		uint32_t debug[] = {28, 0x20004, 0, mode == BAD_DBG ? 5 : 4, 0, 7, 0x0a005825};
		memcpy(peer + 114 + 2 * 204800, debug, sizeof(debug));
		peer[113] = 7;
	}
	if (!irqs || tick != 4) return;
	if (mode == NO_REPLY) return;
	if (mode == WDT_SFR) {
		WR(0x0c) = 16;
		memset(&peer[0x2fe000/4+1], 'A', 4092);
		return;
	}
	if (mode == REVOKED) valid = false;
	if (mode != NO_READ) peer[84] = 3;
	WR(0x0c) = mode == WDT ? 16 : mode == NO_IRQ ? 0 : 4;
	if (mode == REWIND) peer[113] = 0;
	uint32_t data[] = {8, 0x20008, 28, 0x20001, 0, 1, 0x1009, 0, 2};
	if (mode == MALFORMED) data[2] = 31;
	if (mode == EVENT_ERROR) data[3] = 0x21001;
	if (mode == ERROR) data[4] = 0x80000001u;
	if (mode == NO_AVC) data[8] = 1;
	uint32_t *p = peer + 114 + 204800;
	memcpy(p, data, sizeof(data));
	peer[99] = mode == BAD_SIZE ? 204800 : 9;
	if (mode == DUPLICATE) {
		memcpy(p + 9, data + 2, 28);
		peer[99] = 16;
	}
}
static bool prepare(void) { return venus_boot_prepare(&b, (uint8_t *)host, &token); }
int main(void)
{
	host = (uint32_t *)(((uintptr_t)raw + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1));
	powered = true;
	valid = false;
	assert(!prepare() && !maps);
	valid = true;
	assert(!venus_boot_prepare(&b, (uint8_t *)host + 1, &token));
	assert(!venus_boot_prepare((struct venus_boot *)host, (uint8_t *)host, &token));
	assert(!venus_boot_prepare(&b, (uint8_t *)host, (struct venus_smmu_token *)host));
	assert(!venus_boot_start(&b, &token));
	for (mode = GOOD; mode < MAX_CASE; mode++) {
		memset(regs, 0, sizeof(regs));
		memset(peer, 0xa5, sizeof(peer));
		WR(0) = 0x50010000;
		WR(0x10) = 2;
		WR(0x2000) = 5;
		WR(0x2010) = 6;
		writes = irqs = tick = flushes = 0;
		clock_us = 0;
		valid = true;
		bool prepared = prepare();
		assert(prepared == (mode != INVALID_MAP && mode != MASK_FAIL));
		assert(!prepare());
		if (prepared) {
			running = true;
			if (mode == CPU_BUSY) CS(0x204c) = 1;
			if (mode == LOST_MASK) WR(0x10) = 2;
			bool ok = venus_boot_start(&b, &token);
			assert(ok == (mode == GOOD || mode == NO_IRQ));
			if (ok) assert(b.done && b.messages == 2 && b.debug == 1 && b.encoder_mask == 2);
			if (mode == NO_AVC) assert(b.done && b.encoder_mask == 1);
			if (!ok && mode != NO_AVC) assert(!b.done);
			if (mode == ERROR) assert(!b.done && b.error == 0x80000001u);
			if (mode == NO_REPLY) assert(clock_us >= 1000000 && !b.done);
			if (mode == INIT_TIMEOUT) assert(clock_us == 50000 && !b.ready);
			if (mode == BAD_UC || mode == STALE || mode == BAD_SMMU || mode == CPU_BUSY ||
			    mode == MMIO_FAIL) assert(!irqs);
			assert(flushes == 1 + irqs && clock_us <= 1100000);
			if (mode == GOOD) {
				WR(VB_IRQ) = VB_A2H;
				defer_clear = 1;
				assert(venus_boot_finish(&b,&token) && !WR(VB_IRQ));
				WR(VB_IRQ) = VB_WATCHDOG;
				assert(!venus_boot_finish(&b,&token));
				WR(VB_IRQ) = 0;
			}
			unsigned before = writes;
			assert(!venus_boot_start(&b, &token) && !venus_boot_restore(&b, false) && before == writes);
			running = false;
			token.generation++;
			assert(!venus_boot_restore(&b, true) && writes == before);
			token.generation--;
		}
		if (mode == GOOD) {
			WR(VB_IRQ) = VB_A2H;
			defer_clear = 20;
			assert(!venus_boot_restore(&b,true) && maps == 7 && b.owner == &token);
			assert(restore_waits == 10 && WR(VB_IRQ) == VB_A2H);
			defer_clear = 2;
		}
		assert(venus_boot_restore(&b, true) && !b.owner && !maps);
		if (mode == GOOD) assert(!WR(VB_IRQ) && restore_waits == 12);
		assert(WR(0x10) == 2 && WR(0x2000) == 5 && WR(0x2010) == 6);
	}
	printf("VPU5 boot: %u non-coherent RAM and MMIO scenarios passed (simulated peer)\n", MAX_CASE);
	return 0;
}
