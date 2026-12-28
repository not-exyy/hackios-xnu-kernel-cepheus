/* Host only. Link venus-session.c and venus-hfi.c. No MMIO or SMMU attach. */
#ifdef NDEBUG
#error "Run with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "venus-pool.h"

enum { HOST_PAGE = 16384, SMALL_POOL = 8 * 1024 * 1024, SID = 97 };
static struct venus_pool *pool;
static struct venus_session *session, before;
static uint64_t *table;
static uint8_t *uc, *ram;
static uintptr_t bad_va;
static uint64_t bad_pa;
static unsigned flushes;
static bool scatter, change;
static uint32_t rx[VENUS_HFI_RX_BYTES/4];
static uint8_t pixels[1280*720*3/2];

static void *wired(size_t bytes)
{
	void *p = aligned_alloc(HOST_PAGE, bytes);
	assert(p);
	memset(p, 0, bytes);
	return p;
}
static uint64_t phys(uintptr_t va)
{
	if (va == bad_va) return bad_pa;
	if (va == (uintptr_t)pool) return 0x100000000ull;
	if (va == (uintptr_t)session) return 0x100004000ull;
	if (va >= (uintptr_t)table && va - (uintptr_t)table < VENUS_POOL_TABLE_BYTES) {
		uintptr_t off = va - (uintptr_t)table;
		return 0x110000000ull + off + off / HOST_PAGE * HOST_PAGE;
	}
	if (va >= (uintptr_t)uc && va - (uintptr_t)uc < VENUS_HFI_SHARED_BYTES)
		return 0x120000000ull + va - (uintptr_t)uc;
	assert(va >= (uintptr_t)ram && va - (uintptr_t)ram < VENUS_POOL_MAX_BYTES);
	uintptr_t off = va - (uintptr_t)ram;
	return 0x130000000ull + off + (scatter ? off / HOST_PAGE * HOST_PAGE : 0) +
	    (change ? 0x10000000 : 0);
}
static void flush(uintptr_t va, uintptr_t end)
{
	assert(end > va && !((va | end) & 4095));
	assert((va == (uintptr_t)table && end - va == VENUS_POOL_TABLE_BYTES) ||
	    (va >= (uintptr_t)ram && end - (uintptr_t)ram <= VENUS_POOL_MAX_BYTES));
	flushes++;
}

static bool zeroed(const void *p, size_t bytes)
{
	const uint8_t *b = p;
	for (size_t i = 0; i < bytes; i++) if (b[i]) return false;
	return true;
}
static void start(void)
{
	struct venus_hfi h;
	struct venus_session_config cfg = {VENUS_IOVA_FIRST, SID, 6000000, 1, 4, 5};
	memset(uc, 0, VENUS_HFI_SHARED_BYTES);
	assert(!venus_hfi_init(&h, uc, VENUS_HFI_SHARED_BYTES, VENUS_IOVA_FIRST));
	assert(!venus_session_init(session, &h, &cfg));
	/* Start immediately before the requirements response. Exercise the
	 * actual decoder, session plan, bind and property packet generation. */
	session->state = VENUS_REQUIREMENTS;
	session->expected = VENUS_HFI_PROPERTY;
	const uint32_t requirements[] = {148, 0x221009, SID, 1, 0x202001,
	    1, 1382400, 0, 4, 4, 4, 1, 4096,
	    2, 300000, 0, 4, 4, 5, 0, 65536,
	    4, 16384, 65536, 1, 1, 1, 1, 4096,
	    6, 8192, 65536, 1, 1, 1, 1, 8192};
	uint32_t *p = (uint32_t *)uc;
	memcpy(p+114+204800, requirements, sizeof(requirements));
	p[99] = sizeof(requirements)/4;
	struct venus_hfi_reply reply;
	uint32_t kick;
	assert(!venus_session_step(session, rx, sizeof(rx), &reply, &kick));
	assert(session->state == VENUS_BIND && session->count == 11 && !session->bound);
	assert(session->slot[0].minimum_bytes == VENUS_HFI_NV12_BYTES);
	assert(session->slot[10].type == VENUS_HFI_PERSIST && session->slot[10].minimum_bytes == 65536);
	memcpy(&before, session, sizeof(before));
	flushes = 0;
}
static int prepare(unsigned bytes)
{
	return venus_pool_prepare(pool, session, table, ram, bytes, phys, flush);
}
static void reject(unsigned bytes)
{
	assert(prepare(bytes) && !pool->self && !flushes);
	assert(!memcmp(session, &before, sizeof(before)));
	assert(zeroed(table, VENUS_POOL_TABLE_BYTES));
}

static uint64_t walk(uint32_t addr)
{
	uint64_t *page = table;
	for (unsigned shift = 30; shift > 12; shift -= 9) {
		uint64_t e = page[(addr >> shift) & 511];
		if (!e) return 0;
		unsigned k = 1;
		while (k < 20 && e != (phys((uintptr_t)(table + k*512)) | 3)) k++;
		assert(k < 20);
		page = table + k*512;
	}
	return page[(addr >> 12) & 511];
}
static void walk_all(void)
{
	const uint64_t flags = 0x60000000000e43ull;
	unsigned mapped = 0;
	for (uint32_t addr = VENUS_IOVA_FIRST - 4096; addr <= VENUS_POOL_END + 4096; addr += 4096) {
		uint64_t want = 0;
		if (addr >= VENUS_IOVA_FIRST && addr < VENUS_POOL_FIRST)
			want = phys((uintptr_t)uc + (addr - VENUS_IOVA_FIRST)) | flags;
		for (unsigned i = 0; i < pool->count; i++) {
			const struct venus_pool_slot *slot = &pool->slot[i];
			if (addr >= slot->iova && addr - slot->iova < slot->bytes) {
				assert(!want);
				want = phys((uintptr_t)ram + slot->offset + (addr - slot->iova)) | flags;
			}
		}
		assert(walk(addr) == want);
		mapped += !!want;
	}
	assert(mapped == (VENUS_HFI_SHARED_BYTES + pool->used)/4096);
	for (unsigned i = 0; i < pool->count; i++) {
		const struct venus_pool_slot *slot = &pool->slot[i];
		assert(!(slot->iova & (session->slot[i].alignment - 1)));
		assert(!walk(slot->iova-4096) && !walk(slot->iova+slot->bytes));
	}
}
static void test_failures(void)
{
	start();
	reject(0);
	reject(SMALL_POOL + 4096);
	reject(VENUS_POOL_MAX_BYTES + HOST_PAGE);
	reject(HOST_PAGE);
	assert(venus_pool_prepare(pool, session, table, uc, SMALL_POOL, phys, flush));
	assert(venus_pool_prepare(pool, session, (void *)ram, ram, SMALL_POOL, phys, flush));
	assert(venus_pool_prepare(pool, session, table, ram+1, SMALL_POOL, phys, flush));
	assert(venus_pool_prepare(pool, session, table, (uint8_t *)pool, SMALL_POOL, phys, flush));
	assert(venus_pool_prepare(pool, session, table, (uint8_t *)session, SMALL_POOL, phys, flush));
	assert(venus_pool_prepare(pool, session, table, (uint8_t *)(UINTPTR_MAX - HOST_PAGE + 1),
	    SMALL_POOL, phys, flush));
	assert(venus_pool_prepare(pool, session, table, ram, SMALL_POOL, NULL, flush));
	assert(venus_pool_prepare(pool, session, table, ram, SMALL_POOL, phys, NULL));
	table[10239] = 1;
	assert(prepare(SMALL_POOL) && table[10239] == 1 && !flushes);
	table[10239] = 0;
	static const uint64_t bad[] = {0, 1, 0x1000000000ull, 0x97600000, 0x97afc000,
	    0x110000000ull, 0x120000000ull, 0x130000000ull, 0x100000000ull, 0x100004000ull};
	for (unsigned i = 0; i < sizeof(bad)/sizeof(*bad); i++) {
		bad_va = (uintptr_t)ram + SMALL_POOL - HOST_PAGE;
		bad_pa = bad[i];
		reject(SMALL_POOL);
	}
	bad_va = (uintptr_t)ram + 4096;
	bad_pa = 0x130008000ull;
	reject(SMALL_POOL);
	bad_va = (uintptr_t)table + 4*HOST_PAGE;
	bad_pa = 0x120000000ull;
	reject(SMALL_POOL);
	bad_va = (uintptr_t)uc + HOST_PAGE;
	bad_pa = 0x120000000ull;
	reject(SMALL_POOL);
	bad_va = 0;
	scatter = true;
	reject(SMALL_POOL);
	scatter = false;
#define BAD_FIELD(field, val) do { \
	session->field = (val); assert(prepare(SMALL_POOL) && !pool->self && !flushes); \
	memcpy(session, &before, sizeof(before)); \
} while (0)
	BAD_FIELD(count, VENUS_SESSION_SLOTS+1);
	BAD_FIELD(bound, 1);
	BAD_FIELD(state, VENUS_RUNNING);
	BAD_FIELD(slot[1].alignment, 12288);
	BAD_FIELD(slot[3].alignment, 0x80000000u);
	BAD_FIELD(slot[9].type, VENUS_HFI_INPUT);
	BAD_FIELD(slot[0].minimum_bytes, UINT32_MAX);
	BAD_FIELD(slot[4].minimum_bytes, 0);
	BAD_FIELD(slot[2].iova, VENUS_POOL_FIRST);
	BAD_FIELD(slot[7].pending.word[0], 12);
	BAD_FIELD(slot[8].contiguous, 2);
#undef BAD_FIELD
	assert(venus_pool_release(pool, true) && !pool->self);
}
static void test_stream(void)
{
	start();
	memset(ram, 0x6a, SMALL_POOL);
	assert(!prepare(SMALL_POOL) && flushes == 2 && zeroed(ram, SMALL_POOL));
	assert(!memcmp(session, &before, sizeof(before)) && !pool->bound);
	assert(prepare(SMALL_POOL) && venus_pool_release(pool, false) == VENUS_HFI_AGAIN);
	walk_all();
	session->slot[10].minimum_bytes++;
	assert(venus_pool_bind(pool, session) && !session->bound);
	session->slot[10].minimum_bytes--;
	change = true;
	assert(venus_pool_bind(pool, session) == VENUS_HFI_CORRUPT && !session->bound);
	change = false;
	/* Inject a mapping in the guard immediately after UC. */
	table[1024+768] = table[1024];
	assert(venus_pool_bind(pool, session) == VENUS_HFI_CORRUPT && !session->bound);
	table[1024+768] = 0;
	table[1] = table[0];
	assert(venus_pool_bind(pool, session) == VENUS_HFI_CORRUPT && !session->bound);
	table[1] = 0;
	table[512] = table[512+300];
	assert(venus_pool_bind(pool, session) == VENUS_HFI_CORRUPT && !session->bound);
	table[512] = 0;
	assert(!venus_pool_bind(pool, session) && session->bound == 11);
	assert(venus_pool_bind(pool, session) && session->state == VENUS_OUTPUT_SIZE);
	struct venus_hfi_reply reply;
	uint32_t kick, bytes;
	assert(!venus_session_step(session, rx, sizeof(rx), &reply, &kick) && kick);
	assert(session->state == VENUS_REGISTER && ((uint32_t *)uc)[120] == session->slot[4].bytes);
	assert(!venus_pool_buffer(pool, session, 0, &bytes));
	session->state = VENUS_RUNNING;
	uint8_t *input = venus_pool_buffer(pool, session, 0, &bytes);
	assert(input == ram && bytes == VENUS_HFI_NV12_BYTES);
	memset(pixels, 0x71, sizeof(pixels));
	assert(!venus_hfi_pack_nv12(input, bytes, pixels, sizeof(pixels), 1280));
	assert(!venus_pool_sync(pool, session, 0));
	assert(!venus_session_queue(session, 0, 123, 0, &kick));
	assert(!venus_pool_buffer(pool, session, 0, &bytes));
	assert(session->slot[0].pending.word[13] == pool->slot[0].iova);
	assert(!venus_pool_buffer(pool, session, 9, &bytes));
	uint8_t *output = venus_pool_buffer(pool, session, 4, &bytes);
	assert(output && bytes == 303104 && output != input);
	assert(!venus_session_queue(session, 4, 0, 0, &kick));
	assert(!venus_pool_buffer(pool, session, 4, &bytes));
	assert(session->slot[4].pending.word[8] == pool->slot[4].iova);
	assert(venus_pool_release(pool, false) && ram[0] == 0x71);
	/* Model forced stop, drain, SMMU detach and TLBI after failed session. */
	session->state = VENUS_FAILED;
	change = true;
	assert(venus_pool_release(pool, true) == VENUS_HFI_CORRUPT && ram[0] == 0x71 && table[0]);
	change = false;
	session->config.session++;
	assert(venus_pool_release(pool, true) == VENUS_HFI_CORRUPT && ram[0] == 0x71 && table[0]);
	session->config.session--;
	assert(!venus_pool_release(pool, true));
	assert(zeroed(table, VENUS_POOL_TABLE_BYTES) && zeroed(ram, SMALL_POOL));
	assert(zeroed(pool, sizeof(*pool)) && ((uint32_t *)uc)[1] == 456);
}
static void test_limits(void)
{
	start();
	/* Exactly 32 MiB of backing would fit, but the required guard pages
	 * and alignment gaps do not fit in the 32 MiB IOVA window. */
	uint32_t used = 0;
	for (unsigned i = 0; i < session->count-1; i++)
		used += (session->slot[i].minimum_bytes + 4095u) & ~4095u;
	session->slot[10].minimum_bytes = VENUS_POOL_MAX_BYTES - used;
	assert(prepare(VENUS_POOL_MAX_BYTES) == VENUS_HFI_UNSUPPORTED && !pool->self && !flushes);
	start();
	for (unsigned i = session->count; i < VENUS_SESSION_SLOTS; i++)
		session->slot[i] = (struct venus_slot){.type = VENUS_HFI_PERSIST_1,
		    .minimum_bytes = 4096, .alignment = 4096};
	session->count = VENUS_SESSION_SLOTS;
	assert(!prepare(SMALL_POOL));
	walk_all();
	assert(!venus_pool_bind(pool, session) && session->bound == VENUS_SESSION_SLOTS);
	assert(!venus_pool_release(pool, true));
}
static void test_large(void)
{
	start();
	scatter = true;
	for (unsigned i = 0; i < session->count; i++) session->slot[i].contiguous = 0;
	session->slot[10].minimum_bytes = 24 * 1024 * 1024;
	assert(!prepare(VENUS_POOL_MAX_BYTES) && pool->used > 30 * 1024 * 1024);
	assert(table[512+317]); /* last 2 MiB leaf */
	walk_all();
	assert(!venus_pool_bind(pool, session));
	assert(!venus_pool_release(pool, true));
}

static void test_cp_persist(void)
{
	/* Mi 9 720p encoder requirements. Only type 4 uses the external CB. */
	scatter = false;
	struct venus_hfi h;
	struct venus_session_config cfg = {VENUS_IOVA_FIRST, SID, 6000000, 1, 8, 8};
	memset(uc, 0, VENUS_HFI_SHARED_BYTES);
	assert(!venus_hfi_init(&h, uc, VENUS_HFI_SHARED_BYTES, VENUS_IOVA_FIRST));
	assert(!venus_session_init(session, &h, &cfg));
	session->cp_persist = true;
	session->state = VENUS_REQUIREMENTS;
	session->expected = VENUS_HFI_PROPERTY;
	const uint32_t req[] = {244, 0x221009, SID, 1, 0x202001,
	    1, 1413120, 0, 3, 0, 8, 1, 256,
	    2,  691200, 0, 8, 0, 8, 1, 256,
	    4,   64768, 0, 1, 0, 1, 1, 256,
	    6, 3898624, 0, 1, 0, 1, 1, 1,
	    7, 1652064, 0, 1, 0, 1, 1, 1,
	    8, 7651328, 0, 1, 0, 1, 1, 1,
	    9, 1445888, 0, 2, 2, 2, 1, 1};
	uint32_t *p = (uint32_t *)uc;
	memcpy(p+114+204800, req, sizeof(req));
	p[99] = sizeof(req)/4;
	struct venus_hfi_reply reply;
	uint32_t kick, bytes;
	assert(!venus_session_step(session, rx, sizeof(rx), &reply, &kick));
	assert(session->count == 20 && session->slot[19].type == VENUS_HFI_PERSIST);
	memcpy(&before, session, sizeof(before));
	flushes = 0;
	for (unsigned type = VENUS_HFI_PERSIST; type <= VENUS_HFI_PERSIST_1; type++) {
		session->slot[18].type = type;
		session->slot[18].minimum_bytes = VENUS_CP_BYTES;
		assert(prepare(VENUS_POOL_MAX_BYTES) == VENUS_HFI_UNSUPPORTED && !pool->self && !flushes);
		memcpy(session, &before, sizeof(before));
	}
	session->count--;
	assert(prepare(VENUS_POOL_MAX_BYTES) == VENUS_HFI_UNSUPPORTED && !pool->self && !flushes);
	/* Verify the ordinary order and a deliberately interleaved CP slot. */
	for (unsigned pass = 0; pass < 2; pass++) {
		unsigned cp = pass ? 17 : 19;
		memcpy(session, &before, sizeof(before));
		session->slot[19] = before.slot[cp];
		session->slot[cp] = before.slot[19];
		assert(!prepare(VENUS_POOL_MAX_BYTES));
		assert(pool->used == 30081024 && pool->count == 20);
		struct venus_pool_slot *slot = &pool->slot[cp];
		assert(slot->offset == UINT32_MAX && slot->iova == 0x01000000 && slot->bytes == 65536);
		for (unsigned off = 0; off < VENUS_CP_BYTES; off += 4096)
			assert(!walk(VENUS_CP_IOVA + off));
		walk_all();
		slot->offset = 0;
		assert(venus_pool_bind(pool, session) == VENUS_HFI_CORRUPT && !session->bound);
		slot->offset = UINT32_MAX;
		table[512 + (VENUS_CP_IOVA >> 21)] = table[512 + (VENUS_IOVA_FIRST >> 21)];
		assert(venus_pool_bind(pool, session) == VENUS_HFI_CORRUPT && !session->bound);
		table[512 + (VENUS_CP_IOVA >> 21)] = 0;
		assert(!venus_pool_bind(pool, session) && session->bound == 20);
		assert(session->slot[cp].iova == VENUS_CP_IOVA && session->slot[cp].bytes == VENUS_CP_BYTES);
		session->state = VENUS_RUNNING;
		assert(!venus_pool_buffer(pool, session, cp, &bytes));
		assert(venus_pool_sync(pool, session, cp) == VENUS_HFI_INVALID);
		assert(!venus_pool_release(pool, true));
	}
}

int main(void)
{
	pool = wired(HOST_PAGE);
	session = wired(HOST_PAGE);
	table = wired(VENUS_POOL_TABLE_BYTES);
	ram = wired(VENUS_POOL_MAX_BYTES);
	uc = wired(VENUS_HFI_SHARED_BYTES);
	test_failures();
	test_stream();
	test_limits();
	test_large();
	test_cp_persist();
	free(uc);
	free(ram);
	free(table);
	free(session);
	free(pool);
	puts("Venus pool: real session binding, NV12/AVC queueing, guard pages, scatter RAM and wiping passed");
	return 0;
}
