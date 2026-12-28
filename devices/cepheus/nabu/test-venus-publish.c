/* Compile with venus-hfi.c and venus-session.c. A private MMIO model plus
 * separate CPU and SMMU views. mprotect forbids even a read of live UC. */
#ifdef NDEBUG
#error "Run with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "venus-pool.h"
#include "../../../drivers/board/smmu.h"

#define DARWIN_MMIO_TEST 1
#define SMMU_SCTLR_ON 0x1127u
#define SMMU_PHYS 0x15000000u
#define CB 0x84000u
#define REG(off) regs[(off)/4]
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
typedef uintptr_t vm_offset_t;
enum { PAGE_SIZE = 16384, POOL = 8 * 1024 * 1024 };
static vm_offset_t smmu = SMMU_PHYS;
static bool fake, leaving, locked, publishing;
static int darwin_smmu_lock;
static uint32_t regs[0x100000 / 4];
static uint64_t *active, *shadow, initial[2048], visible[2048], leaves[8192];
static uint8_t *uc, *ram;
static struct venus_pool *pool;
static struct venus_session *session;
static struct venus_smmu_token *token;
static unsigned syncs, spins, stores, barriers;
static bool leaves_visible;
static enum {
	NORMAL, ALIAS_TABLE, ALIAS_RAM, ALIAS_TOKEN, FOREIGN_PTE, READBACK, BAD_TLBI,
	FAULT_TLBI, LOST_OWNER, NEW_GENERATION, CORRUPT_LEAF, BAD_UC, END_CASE
} fault;

static bool cepheus_camera(void) { return true; }
static void lck_mtx_lock(int *p) { assert(p == &darwin_smmu_lock && !locked); locked = true; }
static void lck_mtx_unlock(int *p) { assert(p == &darwin_smmu_lock && locked); locked = false; }
static void darwin_barrier(void) { assert(locked); barriers++; }
static void spin_us(unsigned n) { assert(locked && n == 10); spins++; }
static vm_offset_t ml_io_map(uint64_t a, size_t bytes)
{
	assert(locked && bytes == 4096 && (a == smmu + 4096 || a == smmu + CB));
	return a;
}
static uint32_t rd(vm_offset_t a)
{
	assert(locked && a >= smmu && a - smmu < sizeof(regs) && !(a & 3));
	return REG(a - smmu);
}
static void wr(vm_offset_t a, uint32_t value);
static uint64_t kvtophys(vm_offset_t va);
static void darwin_cache_flush(uintptr_t start, uintptr_t end);
#include "venus-smmu.h"
#include "venus-publish.h"

static uint64_t kvtophys(vm_offset_t va)
{
	if (va == (uintptr_t)token) return 0x100000000ull;
	if (va == (uintptr_t)pool) return 0x100004000ull;
	if (va == (uintptr_t)session) return 0x100008000ull;
	if (va >= (uintptr_t)active && va - (uintptr_t)active < VP_HOST)
		return 0x110000000ull + va - (uintptr_t)active;
	if (va >= (uintptr_t)shadow && va - (uintptr_t)shadow < VENUS_POOL_TABLE_BYTES) {
		uintptr_t off = va - (uintptr_t)shadow;
		if (fault == ALIAS_TABLE && off >= 4 * VP_HOST) return 0x110000000ull + off % VP_HOST;
		return 0x120000000ull + off + off/VP_HOST * VP_HOST;
	}
	if (va >= (uintptr_t)ram && va - (uintptr_t)ram < POOL) {
		uintptr_t off = va - (uintptr_t)ram;
		if (off >= POOL - VP_HOST) {
			if (fault == ALIAS_RAM) return 0x110000000ull + off % VP_HOST;
			if (fault == ALIAS_TOKEN) return 0x100000000ull + off % VP_HOST;
		}
		return 0x130000000ull + off + off/VP_HOST * VP_HOST;
	}
	assert(va >= (uintptr_t)uc && va - (uintptr_t)uc < VENUS_HFI_SHARED_BYTES);
	return 0x140000000ull + va - (uintptr_t)uc + (fault == BAD_UC ? 0x1000000 : 0);
}
static void wr(vm_offset_t a, uint32_t value)
{
	assert(locked && a >= smmu && a - smmu < sizeof(regs));
	uint32_t off = (uint32_t)(a - smmu);
	if (off == CB + SMMU_CB_TLBIASID) {
		assert(value == 4);
		if (publishing) {
			assert(stores && leaves_visible && !memcmp(active, visible, sizeof(visible)));
			assert(!memcmp(visible + 1024, initial + 1024, 768*8));
			assert(!memcmp(visible + 1792, shadow + 1792, 256*8));
			assert(!memcmp(visible + 814, shadow + 814, 16*8));
		}
		return;
	}
	if (off == CB + SMMU_CB_TLBSYNC) {
		assert(value == 1);
		syncs++;
		if (publishing && fault == BAD_TLBI) REG(CB + SMMU_CB_TLBSTATUS) = 1;
		if (publishing && fault == FAULT_TLBI) REG(CB + SMMU_CB_FSR) = 2;
		if (publishing && fault == CORRUPT_LEAF) shadow[2048] ^= 0x1000;
		return;
	}
	assert(!publishing); /* no TTBR, SCTLR, SMR or S2CR write */
	if (off == CB + SMMU_CB_FSR) REG(off) &= ~value;
	else REG(off) = value;
}
static void darwin_cache_flush(uintptr_t start, uintptr_t end)
{
	assert(start < end);
	if (!publishing) return;
	assert(end <= (uintptr_t)uc || start >= (uintptr_t)uc + VENUS_HFI_SHARED_BYTES);
	if (start == (uintptr_t)ram) {
		assert(!locked && end-start == POOL);
		if (fault == LOST_OWNER) REG(SMMU_SMR(7)) = 0x80002320;
		if (fault == NEW_GENERATION) token->generation++;
		return;
	}
	if (start == (uintptr_t)shadow) {
		assert(!locked && end-start == VENUS_POOL_TABLE_BYTES);
		return;
	}
	assert(locked);
	if (start == (uintptr_t)shadow + VP_HOST) {
		assert(!stores && end-start == sizeof(leaves));
		memcpy(leaves, shadow + 2048, sizeof(leaves));
		leaves_visible = true;
		return;
	}
	assert(leaves_visible && barriers && start >= (uintptr_t)active &&
	    end-start == 8 && !(start & 7) && end <= (uintptr_t)active + sizeof(visible));
	unsigned i = (unsigned)((start-(uintptr_t)active)/8);
	assert((i >= 1792 || (i >= 814 && i < 830)) && active[i] && !visible[i]);
	assert(active[i] == shadow[i]);
	if (i < 830) {
		assert(!memcmp(visible + 1792, shadow + 1792, 256*8));
		assert(!memcmp(leaves, shadow + 2048, sizeof(leaves)));
	}
	visible[i] = active[i];
	stores++;
	barriers = 0;
	if (stores == 1 && fault == FOREIGN_PTE) active[i+1] = 0x1234;
	if (stores == 2 && fault == READBACK) active[i] = 0;
}

static void *wired(size_t size)
{
	void *p = aligned_alloc(VP_HOST, size);
	assert(p);
	memset(p, 0, size);
	return p;
}
static void setup(void)
{
	fault = NORMAL;
	REG(SMMU_SCR0) = 0x2f0406;
	REG(SMMU_IDR0) = 0x4c017e5e;
	REG(SMMU_IDR1) = 0x60000038;
	for (unsigned i = 0; i < 6; i++) {
		REG(SMMU_SMR(i)) = 0x80001100u + i;
		REG(SMMU_S2CR(i)) = i % 4;
	}
	REG(0x1000 + SMMU_CBAR(4)) = 0x30000;
	assert(!mprotect(uc, VENUS_HFI_SHARED_BYTES, PROT_READ | PROT_WRITE));
	struct venus_hfi h;
	struct venus_session_config cfg = {VENUS_IOVA_FIRST, 71, 6000000, 1, 4, 4};
	assert(!venus_hfi_init(&h, uc, VENUS_HFI_SHARED_BYTES, VENUS_IOVA_FIRST));
	assert(!venus_session_init(session, &h, &cfg));
	session->state = VENUS_BIND;
	session->count = 9;
	for (unsigned i = 0; i < 9; i++) {
		session->slot[i].type = i < 4 ? VENUS_HFI_INPUT : i < 8 ? VENUS_HFI_OUTPUT : VENUS_HFI_SCRATCH;
		session->slot[i].minimum_bytes = i < 4 ? VENUS_HFI_NV12_BYTES : 300000;
		session->slot[i].alignment = i == 8 ? 65536 : 4096;
	}
	syncs = spins = stores = barriers = 0;
	leaves_visible = false;
	assert(venus_smmu_attach(token, active, uc, true) && venus_smmu_confirm(token));
	assert(syncs == 1 && token->bank == 4 && token->slot == 6);
	memcpy(initial, active, sizeof(initial));
	memcpy(visible, active, sizeof(visible));
	assert(!mprotect(uc, VENUS_HFI_SHARED_BYTES, PROT_NONE));
	publishing = true;
}
static int publish(void)
{
	return venus_publish(token, active, pool, session, shadow, ram, POOL);
}

static void finish(void)
{
	publishing = false;
	fault = NORMAL;
	REG(CB + SMMU_CB_TLBSTATUS) = 0;
	REG(SMMU_SMR(7)) = 0;
	token->generation = venus_map.id.generation;
	unsigned before = syncs;
	assert(venus_smmu_detach(token, true) && syncs == before+1);
	memset(active, 0, VP_HOST);
	if (pool->self) assert(!venus_pool_release(pool, true));
	assert(!locked);
}
int main(void)
{
	active = wired(VP_HOST);
	shadow = wired(VENUS_POOL_TABLE_BYTES);
	pool = wired(VP_HOST);
	session = wired(VP_HOST);
	token = wired(VP_HOST);
	ram = wired(POOL);
	size_t len = VENUS_HFI_SHARED_BYTES + VP_HOST;
	void *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	assert(map != MAP_FAILED);
	uc = (void *)(((uintptr_t)map + VP_HOST - 1) & ~(uintptr_t)(VP_HOST - 1));
	setup();
	struct venus_smmu_token copy = *token;
	assert(venus_publish(&copy, active, pool, session, shadow, ram, POOL));
	assert(venus_publish(token, active, pool, session, active, ram, POOL));
	assert(venus_publish(token, active, pool, session, shadow, (uint8_t *)active, POOL));
	REG(CB + SMMU_CB_TTBR0) ^= 0x4000;
	assert(publish());
	REG(CB + SMMU_CB_TTBR0) ^= 0x4000;
	unsigned collision[] = {0, 3, 812, 813, 814, 829, 1024, 1791, 1792, 2047};
	for (unsigned i = 0; i < sizeof(collision)/sizeof(collision[0]); i++) {
		active[collision[i]] ^= 1;
		assert(publish() && !stores && !pool->self);
		active[collision[i]] ^= 1;
	}
	finish();
	for (unsigned i = NORMAL; i < END_CASE; i++) {
		setup();
		fault = i;
		int rc = publish();
		assert(!memcmp(active + 1024, initial + 1024, 768*8));
		assert(!memcmp(active, initial, 814*8));
		assert(!locked && venus_map.sync_needed);
		if (fault == NORMAL) {
			assert(!rc && pool->bound && session->bound == 9 && session->state == VENUS_OUTPUT_SIZE);
			assert(venus_smmu_confirm(token) && syncs == 2 && stores > 255);
			assert(publish() && !active[1792] && pool->self);
			for (unsigned j = 0; j < session->count; j++) {
				struct venus_slot *slot = &session->slot[j];
				for (unsigned k = 0; k < slot->bytes; k += 4096) {
					uint32_t iova = slot->iova + k;
					unsigned page = (iova - VENUS_IOVA_FIRST)/4096;
					uint64_t pte = page < 1024 ? visible[1024+page] : leaves[page-1024];
					uint64_t pa = kvtophys((uintptr_t)ram + pool->slot[j].offset + k);
					assert(pte == (pa | 0x60000000000e43ull));
				}
			}
		} else {
			assert(rc && !pool->bound && !session->bound && session->state == VENUS_BIND);
			if (stores) {
				assert(!venus_smmu_confirm(token) && pool->self == pool);
				assert(venus_pool_release(pool, false) == VENUS_HFI_AGAIN);
			}
			if (fault == BAD_TLBI) assert(spins == 1001);
			if (fault == FOREIGN_PTE) assert(stores == 1 && active[1794] == 0x1234);
			if (fault == READBACK) assert(stores == 2);
		}
		finish();
	}
	assert(!munmap(map, len));
	free(ram);
	free(token);
	free(session);
	free(pool);
	free(shadow);
	free(active);
	puts("Venus publication: live UC protected, 768 PTEs unchanged, guarded leaves, TLBI and failure retention passed");
	return 0;
}
