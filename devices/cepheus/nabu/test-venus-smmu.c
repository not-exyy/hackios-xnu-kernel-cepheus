/* Compile as a normal macOS process. All MMIO, clock and physical-address
 * operations below target this model, with the XNU driver's register map. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "venus-session.h"
#include "venus-uc.h"
#include "../../../drivers/board/smmu.h"

#define DARWIN_MMIO_TEST 1
#define SMMU_SCTLR_ON 0x1127u
#define SMMU_PHYS 0x15000000u
#define CB 0x84000u
#define REG(off) regs[(off)/4]
#define say(...) ((void)0)
typedef uintptr_t vm_offset_t;
static vm_offset_t smmu = SMMU_PHYS;
static bool fake, board = true, locked, refuse_map, stall, bad_page, contested;
static int darwin_smmu_lock;
static bool qcom, ignore_encoding, inject_fault, format_after_enable;
static unsigned encoded, ignored;
static bool sticky_cbar, fail_root, fail_tlb;
static unsigned disturb;

static unsigned writes, dropped, flushes, syncs, spins;
static uint32_t regs[0x100000 / 4], initial[0x100000 / 4];
_Alignas(4096) static uint64_t table[VENUS_UC_TABLE_BYTES / 8];
_Alignas(4096) static uint8_t uc[VENUS_HFI_SHARED_BYTES];

static bool cepheus_camera(void) { return board; }
static void lck_mtx_lock(int *p) { assert(p == &darwin_smmu_lock && !locked); locked = true; }
static void lck_mtx_unlock(int *p) { assert(p == &darwin_smmu_lock && locked); locked = false; }
static void darwin_barrier(void) { assert(locked); }
static void spin_us(unsigned n) { assert(locked && n == 10); spins++; }
static void darwin_cache_flush(uintptr_t start, uintptr_t end)
{
	assert(locked && ((start == (uintptr_t)table && end - start == sizeof(table)) ||
	    (start == (uintptr_t)uc && end - start == sizeof(uc))));
	flushes |= start == (uintptr_t)table ? 1 : 2;
}
static uint64_t kvtophys(vm_offset_t va)
{
	assert(locked);
	if (va >= (uintptr_t)table && va < (uintptr_t)table + sizeof(table))
		return 0x120000000ull + va - (uintptr_t)table;
	assert(va >= (uintptr_t)uc && va < (uintptr_t)uc + sizeof(uc));
	return bad_page ? 0x97600000 : 0x130000000ull + va - (uintptr_t)uc;
}
static vm_offset_t ml_io_map(uint64_t pa, size_t bytes)
{
	assert(locked && bytes == 4096 && (pa == smmu + 4096 || pa == smmu + CB || pa == smmu + CB + 4096));
	return refuse_map ? 0 : pa;
}
static uint32_t rd(vm_offset_t a)
{
	assert(locked && a >= smmu && a - smmu < sizeof(regs) && !(a & 3));
	if (a == smmu + CB + SMMU_CB_FSR && format_after_enable &&
	    REG(0x1000 + SMMU_CBA2R(4)) == 1) return REG(a - smmu) | 0x400u;
	return REG(a - smmu);
}
static void wr(vm_offset_t a, uint32_t v)
{
	assert(locked && flushes == 3 && a >= smmu && a - smmu < sizeof(regs) && !(a & 3));
	vm_offset_t off = a - smmu;
	if ((off >= CB + 4096 && off < CB + 8192) || off == SMMU_SMR(7) || off == SMMU_S2CR(7) ||
	    off == 0x1000 + SMMU_CBAR(5) || off == 0x1000 + SMMU_CBA2R(5)) {
		assert(REG(SMMU_SMR(6)) == 0x80602300 && REG(SMMU_S2CR(6)) == 4);
		if (off == CB + 4096 + SMMU_CB_TLBIASID) { assert(v == 5); return; }
		if (off == CB + 4096 + SMMU_CB_TLBSYNC) { assert(v == 1); return; }
		if (off == SMMU_SMR(7) && (v >> 31))
			assert(v == 0x80602304 && REG(SMMU_S2CR(7)) == 5 && REG(CB+4096+SMMU_CB_SCTLR) == 0x127);
		else if (off != SMMU_SMR(7)) assert(!(REG(SMMU_SMR(7)) >> 31));
		if (off == CB + 4096 + SMMU_CB_SCTLR) v &= ~0x1000u;
		REG(off) = v;
		return;
	}
	if (off == CB + SMMU_CB_TLBIASID) {
		assert(v == 4);
		return;
	}
	if (off == CB + SMMU_CB_TLBSYNC) {
		assert(v == 1);
		syncs++;
		if (stall || (fail_tlb && syncs == 3)) REG(CB + SMMU_CB_TLBSTATUS) = 1;
		return;
	}
	if (off == CB + SMMU_CB_FSR) {
		assert(v && !(v & ~SMMU_FSR_ALL));
		REG(off) &= ~v;
		return;
	}
	assert((off >= CB && off <= CB + SMMU_CB_MAIR1) ||
	    off == SMMU_SMR(6) || off == SMMU_S2CR(6) ||
	    off == 0x1000 + SMMU_CBAR(4) || off == 0x1000 + SMMU_CBA2R(4));
	if (off != SMMU_SMR(6)) assert(!(REG(SMMU_SMR(6)) >> 31));
	if (off == SMMU_SMR(6) && (v >> 31)) {
		assert(v == 0x80602300 && REG(SMMU_S2CR(6)) == 4 &&
		    REG(CB + SMMU_CB_SCTLR) == 0x127 && syncs);
	}
	if (off == CB + SMMU_CB_SCTLR) v &= ~0x1000u;
	if (++writes == dropped) return;
	if (fail_root && off == CB + SMMU_CB_TTBR0 + 4 && !v) return;
	if (sticky_cbar && off == 0x1000 + SMMU_CBAR(4) && !v) {
		assert(!(REG(SMMU_SMR(6)) >> 31) && !REG(CB + SMMU_CB_SCTLR) && syncs >= 3);
		for (unsigned i = 0; i < 16; i += 4) assert(!REG(CB + SMMU_CB_TTBR0 + i));
		if (disturb) REG(disturb) ^= 1;
		return;
	}
	if (off == SMMU_S2CR(6) && v == 4 && inject_fault) REG(CB + SMMU_CB_FSR) = 2;
	if (off == SMMU_S2CR(6) && qcom) {
		if (v == 0x200ff) {
			assert(!(REG(SMMU_SMR(6)) >> 31) && !(REG(CB + SMMU_CB_SCTLR) & 1));
			assert(REG(CB + SMMU_CB_TTBR0) == (sticky_cbar ? 0 : initial[(CB + SMMU_CB_TTBR0)/4]));
			ignored++;
			return;
		}
		if (v == 0x100ff) {
			assert(!(REG(SMMU_SMR(6)) >> 31) && ignored >= 2 && syncs >= 2);
			encoded++;
			if (ignore_encoding) return;
			v = 0x200ff;
		}
	}
	if (contested && off == SMMU_SMR(6)) v = 0x80001234;
	REG(off) = v;
}

#include "venus-smmu.h"

static struct venus_smmu_token t;
static bool attach(void) { return venus_smmu_attach(&t, table, uc, true); }
static bool detach(void) { return venus_smmu_detach(&t, true); }
static void prepare(void)
{
	assert(!t.generation && !locked);
	memset(table, 0, sizeof(table));
	memcpy(regs, initial, sizeof(regs));
	writes = dropped = flushes = syncs = spins = 0;
}
static void restored(void)
{
	assert(!t.generation && !locked && !memcmp(regs, initial, sizeof(regs)));
	assert(!venus_smmu_confirm(&t) && !detach());
}
static void blocked(void)
{
	assert(!attach() && !t.generation && !writes && !locked);
	prepare();
}

int main(void)
{
	REG(SMMU_SCR0) = 0x2f0406;
	REG(SMMU_IDR0) = 0x4c017e5e;
	REG(SMMU_IDR1) = 0x60000038;
	for (unsigned i = 0; i < 6; i++) {
		REG(SMMU_SMR(i)) = 0x80001100u + i;
		REG(SMMU_S2CR(i)) = i % 4;
	}
	REG(SMMU_SMR(6)) = 0x1234;
	REG(SMMU_S2CR(6)) = 3;
	REG(0x1000 + SMMU_CBAR(4)) = 0x30000;
	REG(0x1000 + SMMU_CBA2R(4)) = 0;
	REG(CB + SMMU_CB_SCTLR) = 0xe0;
	for (unsigned off = 0x10; off <= 0x3c; off += 4) REG(CB + off) = 0x5a000000u + off;
	memcpy(initial, regs, sizeof(regs));
	prepare();
	assert(!venus_smmu_attach(NULL, table, uc, true));
	assert(!venus_smmu_attach(&t, table, uc, false));
	assert(!venus_smmu_attach(&t, table, uc + 1, true));
	assert(!venus_smmu_attach((void *)table, table, uc, true));
	assert(!venus_smmu_attach((void *)uc, table, uc, true));
	fake = true; blocked(); fake = false;
	board = false; blocked(); board = true;
	refuse_map = true; blocked(); refuse_map = false;
	bad_page = true; blocked(); bad_page = false;
	REG(SMMU_IDR0)++; blocked();
	REG(SMMU_IDR1)++; blocked();
	REG(SMMU_SCR0) |= 1; blocked();
	REG(SMMU_SCR0) |= 8; blocked();
	REG(SMMU_SCR0) &= ~0x400u; blocked();
	REG(SMMU_SGFSR) = 1; blocked();
	REG(CB + SMMU_CB_TLBSTATUS) = 1; blocked();
	REG(CB + SMMU_CB_FSR) = 2; blocked();
	REG(CB + SMMU_CB_SCTLR) |= 1; blocked();
	REG(SMMU_SMR(93)) = 0x80002360; blocked();
	REG(SMMU_SMR(93)) = 0x81002220; blocked();
	for (unsigned i = 0; i < 94; i++) REG(SMMU_SMR(i)) = 0x80001000u + i;
	blocked();
	for (unsigned i = 0; i < 56; i++) {
		REG(SMMU_SMR(i)) = 0x80001000u + i;
		REG(SMMU_S2CR(i)) = i;
	}
	blocked();

	assert(attach() && t.generation && t.slot == 6 && t.bank == 4 && venus_smmu_confirm(&t));
	assert(REG(CB + SMMU_CB_TTBR0) == 0x20000000 && REG(CB + SMMU_CB_TTBR0 + 4) == 0x40001);
	assert(REG(CB + SMMU_CB_TCR) == 0x803519 && REG(CB + SMMU_CB_MAIR0) == 0xf404ff44);
	struct venus_smmu_token second = {0};
	lck_mtx_lock(&darwin_smmu_lock);
	REG(SMMU_SMR(8)) = 0x80602304;
	assert(!venus_smmu_install(&venus_np, &second, 0x140000000ull));
	REG(SMMU_SMR(8)) = 0;
	assert(venus_smmu_install(&venus_np, &second, 0x140000000ull));
	assert(second.bank == 5 && second.slot == 7 && venus_np.active);
	lck_mtx_unlock(&darwin_smmu_lock);
	assert(venus_smmu_confirm(&t) && !detach());
	REG(CB + 4096 + SMMU_CB_FSR) = 2;
	assert(!venus_smmu_confirm(&t));
	REG(CB + 4096 + SMMU_CB_FSR) = 0;
	lck_mtx_lock(&darwin_smmu_lock);
	assert(venus_smmu_restore(&venus_np, &second));
	lck_mtx_unlock(&darwin_smmu_lock);
	assert(!second.generation && !venus_np.owner && venus_smmu_confirm(&t));
	struct venus_smmu_token copy = t;
	unsigned setup = writes;
	assert(!attach() && !venus_smmu_confirm(&copy) && !venus_smmu_detach(&copy, true));
	assert(!venus_smmu_detach(&t, false));
	t.generation++;
	assert(!venus_smmu_confirm(&t) && !detach());
	t = copy;
	uint32_t conflict[] = {SMMU_SMR(6), SMMU_S2CR(6), CB + SMMU_CB_TTBR0,
	    0x1000 + SMMU_CBA2R(4), CB + SMMU_CB_MAIR0, CB + SMMU_CB_SCTLR};
	for (unsigned i = 0; i < sizeof(conflict) / sizeof(*conflict); i++) {
		REG(conflict[i]) ^= 1;
		assert(!venus_smmu_confirm(&t) && !detach() && writes == setup);
		REG(conflict[i]) ^= 1;
	}
	REG(SMMU_SMR(93)) = 0x80002340;
	assert(!venus_smmu_confirm(&t) && !detach() && writes == setup);
	REG(SMMU_SMR(93)) = 0x80002000;
	REG(SMMU_S2CR(93)) = 4;
	assert(!venus_smmu_confirm(&t) && !detach() && writes == setup);
	REG(SMMU_SMR(93)) = REG(SMMU_S2CR(93)) = 0;
	assert(venus_smmu_confirm(&t) && detach() && syncs == 2);
	unsigned total = writes;
	restored();

	for (unsigned i = 1; i <= total; i++) {
		prepare();
		dropped = i;
		if (i <= setup) assert(!attach());
		else {
			assert(attach() && !detach() && t.generation);
			assert(!venus_smmu_confirm(&t) && detach());
		}
		restored();
	}
	for (unsigned phase = 0; phase < 2; phase++) {
		prepare();
		if (phase) assert(attach());
		stall = true;
		assert(!(phase ? detach() : attach()) && t.generation && spins == 1001);
		assert(!venus_smmu_confirm(&t) && !detach());
		stall = false;
		REG(CB + SMMU_CB_TLBSTATUS) = 0;
		assert(detach());
		restored();
	}
	prepare();
	contested = true;
	assert(!attach() && t.generation && writes == setup && REG(SMMU_SMR(6)) == 0x80001234);
	assert(!detach() && writes == setup);
	contested = false;
	REG(SMMU_SMR(6)) = 0x1234;
	assert(detach());
	restored();
	prepare();
	assert(attach() && t.generation != copy.generation);
	REG(CB + SMMU_CB_FSR) = 1u << 30;
	assert(!venus_smmu_confirm(&t) && !detach() && writes == setup && t.generation);
	REG(CB + SMMU_CB_FSR) = 2;
	REG(SMMU_SGFSR) = 3;
	assert(!venus_smmu_confirm(&t) && detach() && REG(SMMU_SGFSR) == 3);
	REG(SMMU_SGFSR) = 0;
	restored();
	/* An ordinary free route wins over an earlier FAULT entry. */
	prepare();
	REG(SMMU_S2CR(6)) = 0x200ff;
	lck_mtx_lock(&darwin_smmu_lock);
	assert(venus_smmu_scan(&venus_map, true) && venus_map.id.slot == 7 && !writes);
	lck_mtx_unlock(&darwin_smmu_lock);
	/* Reject unused entries with unrecognized or direct routes. */
	for (unsigned i = 6; i < 94; i++) REG(SMMU_S2CR(i)) = 0x100ff;
	blocked();
	/* Mi 9 power1: free slot 6, saved FAULT/0xff, ordinary FAULT
	 * writes ignored. Exercise rollback before publication and detach. */
	for (unsigned i = 6; i < 94; i++) initial[SMMU_S2CR(i)/4] = 0x200ff;
	/* power2: FORMAT=2 appears as soon as the 64-bit bank is selected.
	 * It remains present after an actual fault is acknowledged. */
	format_after_enable = true;
	for (unsigned phase = 0; phase < 3; phase++) {
		prepare();
		qcom = true;
		ignored = encoded = 0;
		inject_fault = phase == 0;
		ignore_encoding = phase == 2;
		if (inject_fault) assert(!attach());
		else {
			assert(attach() && venus_smmu_confirm(&t));
			if (ignore_encoding) {
				assert(!detach() && t.generation);
				assert(!(REG(CB + SMMU_CB_SCTLR) & 1) && !(REG(SMMU_SMR(6)) >> 31));
				ignore_encoding = false;
			}
			assert(detach());
		}
		assert(ignored == 2 * encoded && encoded == 1 + (phase == 2));
		restored();
	}
	qcom = false;
	format_after_enable = false;
	prepare();
	assert(attach() && detach());
	restored();
	for (unsigned format = 0x200; format <= 0x600; format += 0x200) {
		initial[(CB + SMMU_CB_FSR)/4] = format;
		prepare();
		assert(attach() && venus_smmu_confirm(&t));
		REG(CB + SMMU_CB_FSR) |= 2;
		assert(!venus_smmu_confirm(&t) && detach());
		restored();
	}
	/* power3, CBAR remains Stage 1 and CBA2R remains 64-bit. Verify
	 * both roots, SCTLR, SMR, S2CR and completed TLB synchronization. */
	initial[(0x1000 + SMMU_CBAR(4))/4] = 0;
	initial[(CB + SMMU_CB_SCTLR)/4] = 0x16ee6702;
	initial[(CB + SMMU_CB_FSR)/4] = 0;
	prepare();
	assert(attach() && detach() && !venus_map.parked);
	restored();
	sticky_cbar = format_after_enable = qcom = true;
	const unsigned changes[] = {0, 0x1000 + SMMU_CBAR(4), 0x1000 + SMMU_CBA2R(4),
	    CB + SMMU_CB_SCTLR, CB + SMMU_CB_TTBR0, CB + SMMU_CB_TTBR1 + 4};
	for (unsigned i = 0; i < sizeof(changes)/sizeof(changes[0]); i++) {
		prepare();
		assert(attach() && venus_smmu_confirm(&t));
		disturb = changes[i];
		if (disturb) {
			assert(!detach() && t.generation && !venus_map.parked);
			REG(disturb) ^= 1;
			disturb = 0;
		} else {
			fail_root = true;
			assert(!detach() && t.generation && !venus_map.parked);
			fail_root = false;
			fail_tlb = true;
			assert(!detach() && t.generation && !venus_map.parked);
			fail_tlb = false;
			REG(CB + SMMU_CB_TLBSTATUS) = 0;
		}
		assert(detach() && !t.generation && venus_map.parked);
		assert(REG(0x1000 + SMMU_CBAR(4)) == SMMU_CBAR_STAGE_1);
		assert(REG(0x1000 + SMMU_CBA2R(4)) == 1 && !REG(CB + SMMU_CB_SCTLR));
		assert(!(REG(SMMU_SMR(6)) >> 31) && REG(SMMU_S2CR(6)) == 0x200ff);
		for (unsigned j = 0; j < 16; j += 4) assert(!REG(CB + SMMU_CB_TTBR0 + j));
		assert(!REG(CB + SMMU_CB_TLBSTATUS) && syncs >= 3);
	}
	printf("Venus SMMU model: %u dropped writes recovered, conflict, token, TLB and Qualcomm FAULT restore passed\n", total);
	return 0;
}
