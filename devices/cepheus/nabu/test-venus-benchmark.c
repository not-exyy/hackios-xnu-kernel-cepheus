/* Host-only synthetic HFI peer. Exercise the real session, queues and pool.
 * These packets test Annex B boundaries and accounting, not decoded video. */
#ifdef NDEBUG
#error "Run with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define say(...) printf(__VA_ARGS__)
#include "venus-benchmark.h"

enum { SID = 97, INPUTS = 8, OUTPUTS = 8, COUNT = INPUTS + OUTPUTS };
enum { RAM_BYTES = 16 * 1024 * 1024 };
static struct venus_pool *pool;
static struct venus_session *session;
static uint32_t *mem;
static uint64_t *table;
static uint8_t *ram;
static struct venus_benchmark b;
static struct venus_hfi_reply r;
static uint32_t rx[VENUS_HFI_RX_BYTES / 4], kick, syncs;
static uint32_t *cq, *mq;
static uint32_t *commands, *messages;
static uint64_t now;

static uint64_t phys(uintptr_t va)
{
	if (va == (uintptr_t)pool) return 0x100000000ull;
	if (va == (uintptr_t)session) return 0x100004000ull;
	if (va - (uintptr_t)table < VENUS_POOL_TABLE_BYTES) return 0x110000000ull + (va - (uintptr_t)table);
	if (va - (uintptr_t)mem < VENUS_HFI_SHARED_BYTES) return 0x120000000ull + (va - (uintptr_t)mem);
	assert(va - (uintptr_t)ram < RAM_BYTES);
	return 0x130000000ull + (va - (uintptr_t)ram);
}

static void flush(uintptr_t va, uintptr_t end)
{
	if (!pool->bound) return;
	for (unsigned i = 0; i < COUNT; i++) {
		if (va != (uintptr_t)ram + pool->slot[i].offset) continue;
		assert(end == va + pool->slot[i].bytes && !session->slot[i].pending.word[0]);
		syncs++;
		return;
	}
	assert(0);
}

static void start(void)
{
	struct venus_hfi h;
	const struct venus_session_config cfg = { VENUS_IOVA_FIRST, SID, 6000000, 1, INPUTS, OUTPUTS };
	memset(mem, 0, VENUS_HFI_SHARED_BYTES);
	memset(pool, 0, sizeof(*pool));
	memset(table, 0, VENUS_POOL_TABLE_BYTES);
	assert(!venus_hfi_init(&h, mem, VENUS_HFI_SHARED_BYTES, VENUS_IOVA_FIRST));
	assert(!venus_session_init(session, &h, &cfg));
	session->state = VENUS_BIND;
	session->count = COUNT;
	for (unsigned i = 0; i < COUNT; i++) {
		session->slot[i].type = i < INPUTS ? VENUS_HFI_INPUT : VENUS_HFI_OUTPUT;
		session->slot[i].alignment = VP_PAGE;
		session->slot[i].minimum_bytes = i < INPUTS ? VENUS_HFI_NV12_BYTES : 300000;
	}
	assert(!venus_pool_prepare(pool, session, table, ram, RAM_BYTES, phys, flush));
	assert(!venus_pool_bind(pool, session));
	assert(venus_benchmark_init(&b, pool, session) == VENUS_HFI_INVALID);
	session->state = VENUS_RUNNING;
	assert(!venus_benchmark_init(&b, pool, session));
	now = 10000000;
	syncs = 0;
}

static void submit(unsigned slot)
{
	unsigned before = syncs;
	assert(!venus_benchmark_queue(&b, now, &kick) && kick);
	assert(syncs > before && cq[13] > cq[12]);
	const uint32_t *p = commands + cq[12];
	assert(p[0] == 4 * (cq[13] - cq[12]));
	assert(!memcmp(p, session->slot[slot].pending.word, p[0]));
	assert(p[0] == (slot < INPUTS ? 64 : 44));
	assert(b.outstanding[slot] == p[slot < INPUTS ? 12 : 7]);
	cq[12] = cq[13];
}

static void again(void)
{
	assert(venus_benchmark_queue(&b, now, &kick) == VENUS_HFI_AGAIN && !kick);
}

static void prime(void)
{
	start();
	for (unsigned i = INPUTS; i < COUNT; i++) submit(i);
	cq[12] = cq[13] + 1;
	again();
	assert(!b.sent && !session->have_input);
	cq[12] = cq[13];
	for (unsigned i = 0; i < INPUTS; i++) submit(i);
	again();
	assert(b.sent == INPUTS && b.start_us == now);
	assert(venus_benchmark_init(&b, pool, session) == VENUS_HFI_INVALID);
	assert(ram[160 * 1280] == 178 && ram[720 * 1280] == 0);
	assert(ram[VENUS_HFI_UV_OFFSET + 80 * 1280] == 54);
	assert(ram[VENUS_HFI_UV_OFFSET + 367 * 1280] == 128);
	assert(!ram[VENUS_HFI_NV12_BYTES-1]);
	assert(ram[pool->slot[1].offset + 160 * 1280] == 40);
	assert(memcmp(ram, ram + pool->slot[1].offset, 1280 * 120));
}

static int inject(const uint32_t *p)
{
	assert(mq[12] == mq[13] && mq[13] + p[0]/4 < 204800);
	memcpy(messages + mq[13], p, p[0]);
	mq[13] += p[0]/4;
	assert(!venus_session_step(session, rx, sizeof(rx), &r, &kick));
	return venus_benchmark_receive(&b, &r, now);
}

static void ebd(unsigned slot)
{
	const uint32_t *p = session->slot[slot].pending.word;
	assert(p[0] == 64);
	const uint32_t packet[20] = { 80, VENUS_HFI_EMPTY_DONE, SID, 0, 0, 0, p[12], p[13] };
	assert(!inject(packet));
	assert(venus_benchmark_receive(&b, &r, now) == VENUS_HFI_CORRUPT);
}

static int fbd(unsigned slot, uint32_t flags, uint64_t pts, uint32_t tag,
    const uint8_t *payload, uint32_t bytes)
{
	const uint32_t *p = session->slot[slot].pending.word;
	assert(p[0] == 44 && bytes + 17 <= p[5]);
	if (bytes) memcpy(ram + pool->slot[slot].offset + 17, payload, bytes);
	const uint32_t packet[19] = { 76, VENUS_HFI_FILL_DONE, SID, (uint32_t)(pts >> 32),
	    (uint32_t)pts, 0, flags, 0, 0, 0, 17, p[5], bytes, tag, p[7], 1, p[8], 0, 0 };
	return inject(packet);
}

static void run(bool embedded_eos, bool duplicate)
{
	prime();
	const uint8_t config[] = { 0, 0, 0, 1, 0x67, 55, 0, 0, 1, 0x68, 23 };
	assert(!fbd(INPUTS, VENUS_HFI_CODEC_CONFIG, 0, 0, config, sizeof(config)));
	assert(b.configs == 1 && !b.received && !b.first_us);
	submit(INPUTS);
	for (unsigned i = 0; i < VENUS_BENCHMARK_FRAMES; i++) {
		unsigned in = i % INPUTS, out = INPUTS + (i + 1) % OUTPUTS;
		uint32_t *p = session->slot[in].pending.word;
		assert(!p[6] && p[10] == VENUS_HFI_NV12_BYTES);
		uint64_t pts = ((uint64_t)p[4] << 32) | p[5];
		uint32_t tag = p[12], flags = VENUS_HFI_END_FRAME;
		assert(pts == (i+1) * 1000000ull / 30 && tag == b.input_tag[i % VENUS_SESSION_SLOTS]);
		if (!i) flags |= VENUS_HFI_SYNC;
		if (embedded_eos && i+1 == VENUS_BENCHMARK_FRAMES) flags |= VENUS_HFI_EOS;
		now += 25000;
		if (!(i & 1)) {
			ebd(in);
			if (!b.draining) submit(in);
		}
		uint8_t au[] = { 0, 0, 1, 9, 0xf0, 0, 0, 0, 1, i ? 0x41 : 0x65,
		    0x88, (uint8_t)(duplicate && i == 7 ? 22 : 16 + i), 0x80, 0 };
		assert(!fbd(out, flags, pts, i == 4 ? 0 : tag, au, sizeof(au)));
		assert(b.received == i + 1);
		if (!b.eos) submit(out);
		if (i & 1) {
			ebd(in);
			if (!b.draining) submit(in);
		}
		again();
	}
	assert(b.sent == 120 && b.received == 120 && b.idr == 1 && b.untagged == 1);
	assert(b.distinct == (duplicate ? 119u : 120u));
	assert(b.first_us == b.start_us + 25000 && b.last_us - b.first_us == 119 * 25000);
	assert(b.max_gap_us == 25000 && b.bytes == 14 * 120);
	assert(session->slot[0].pending.word[6] == 1 && !session->slot[0].pending.word[10]);
	if (!embedded_eos) {
		assert(session->state == VENUS_DRAINING && !b.eos);
		ebd(0);
		now += 500;
		assert(!fbd(INPUTS + 1, VENUS_HFI_EOS, 0, 0, NULL, 0));
	}
	assert(session->state == VENUS_EOS && b.eos && b.eos_us == now);
	assert(b.returned == (embedded_eos ? 120u : 121u));
	assert(venus_benchmark_report(&b) == !duplicate);
	again();
	assert(!venus_session_close(session) && session->state == VENUS_FLUSH);
}

static bool ready, room;
static unsigned reads, stores;
static const uint8_t sample[] = {0,0,1,0x65,0x88,0x80};

static bool pending(void) { return ready; }
static int source(uint8_t *dst, uint32_t size, uint32_t index)
{
	assert(ready && index == b.sent && size >= VENUS_HFI_NV12_BYTES);
	if (!reads++) return VENUS_HFI_AGAIN; /* Warm-up. */
	memset(dst, 0x7d, size);
	return VENUS_HFI_OK;
}
static bool store(const uint8_t *data, uint32_t size, uint32_t index, uint64_t arrival)
{
	assert(!index && arrival == now && size == sizeof(sample) && !memcmp(data, sample, size));
	stores++;
	return room;
}

static void physical(bool space)
{
	start();
	ready = false;
	room = space;
	reads = stores = 0;
	b.limit = 1;
	b.available = pending;
	b.source = source;
	b.store = store;
	for (unsigned i = INPUTS; i < COUNT; i++) submit(i);
	unsigned before = syncs;
	again();
	assert(!reads && syncs == before);
	ready = true;
	again();
	assert(reads == 1 && !b.sent && !b.prepared);
	cq[12] = cq[13] + 1;
	again();
	assert(reads == 2 && b.prepared && !b.sent);
	cq[12] = cq[13];
	ready = false;
	submit(0); /* Retry the same prepared frame, even without new RAW. */
	assert(reads == 2 && ram[0] == 0x7d && b.sent == 1);
	submit(1); /* EOS must not wait for another frame. */
	ebd(0);
	now += 24000;
	assert(fbd(INPUTS, VENUS_HFI_SYNC, 33333, b.input_tag[0], sample, sizeof(sample)) ==
	    (space ? VENUS_HFI_OK : VENUS_HFI_SPACE));
	assert(stores == 1 && b.received == (unsigned)space);
}

/* With a lagging previous picture, continue to drain the output port
 * before starting the next synchronous RAW operation. */
static void wait_vcl(bool reply)
{
	start();
	ready = room = true;
	reads = 1;
	b.limit = 2;
	b.available = pending;
	b.source = source;
	for (unsigned i = INPUTS; i < COUNT; i++) submit(i);
	submit(0);
	ebd(0);
	now += 33333;
	again();
	now += 5999;
	again();
	assert(b.wait_count == 1 && reads == 2 && !b.wait_expired);
	if (reply) {
		assert(!fbd(INPUTS, VENUS_HFI_SYNC, 33333, b.input_tag[0], sample, sizeof(sample)));
		submit(INPUTS);
	} else now++;
	submit(1);
	assert(b.wait_count == 1 && reads == 3 && !b.wait_since_us);
	assert(b.wait_expired == (unsigned)!reply);
	submit(2);
	assert(b.draining);
}

static void bounded(unsigned limit)
{
	start();
	b.limit = limit;
	for (unsigned i = INPUTS; i < COUNT; i++) submit(i);
	for (unsigned i = 0; i <= limit; i++) submit(i);
	assert(session->state == VENUS_DRAINING && b.sent == limit && !b.eos);
	const uint32_t *cmd = session->slot[limit].pending.word;
	assert(cmd[6] == VENUS_HFI_EOS && !cmd[10] && !cmd[4] && !cmd[5]);
	again();
	if (limit) {
		const uint8_t idr[] = { 0, 0, 1, 0x65, 0x88, 0x80 };
		ebd(0);
		now += 100;
		assert(!fbd(INPUTS, VENUS_HFI_SYNC, 33333, b.input_tag[0], idr, sizeof(idr)));
	}
	ebd(limit);
	assert(!fbd(INPUTS+limit, VENUS_HFI_EOS, 0, 0, NULL, 0));
	assert(b.returned == limit+1 && b.received == limit && b.idr == limit && b.eos);
	assert(!venus_session_close(session));
}

static int stream_input(uint8_t *dst, uint32_t size, uint32_t index)
{
	assert(index == b.sent && size >= VENUS_HFI_NV12_BYTES);
	dst[0] = (uint8_t)index;
	return VENUS_HFI_OK;
}

static bool stream_output(const uint8_t *data, uint32_t size, uint32_t index, uint64_t arrival)
{
	assert(index == b.received && arrival == now && size == sizeof(sample));
	assert(data[3] == (index < VENUS_BENCHMARK_MAX ? 0x65 : 0x41));
	return true;
}

static void stream_start(void)
{
	start();
	b.streaming = true;
	b.source = stream_input;
	b.store = stream_output;
	for (unsigned i = INPUTS; i < COUNT; i++) submit(i);
}

/* A long recording crosses the diagnostic and warm-session budgets.
 * The second signature lies outside the prefix. Validate every FBD. */
static void movie(unsigned frames)
{
	stream_start();
	now += 100000000;
	for (unsigned i = 0; i < frames; i++) {
		unsigned in = i % INPUTS, out = INPUTS + i % OUTPUTS;
		submit(in);
		assert(!b.draining && b.sent == i+1);
		uint32_t tag = session->slot[in].pending.word[12];
		ebd(in);
		now += 33333;
		uint8_t au[] = { 0, 0, 1, i < VENUS_BENCHMARK_MAX ? 0x65 : 0x41, 0x88, 0x80 };
		assert(!fbd(out, VENUS_HFI_END_FRAME, (i+1)*1000000ull / 30, tag, au, sizeof(au)));
		submit(out);
	}
	assert(b.sent == frames && b.received == frames && b.distinct == !!frames);
	assert(b.idr == (frames < VENUS_BENCHMARK_MAX ? frames : VENUS_BENCHMARK_MAX));
	if (frames == 4500) assert(b.last_us - b.start_us > 92000000);
	b.finish = true;
	submit(frames % INPUTS);
	assert(b.draining && session->state == VENUS_DRAINING);
	ebd(frames % INPUTS);
	assert(!fbd(INPUTS + frames % OUTPUTS, VENUS_HFI_EOS, 0, 0, NULL, 0));
	assert(b.eos && b.returned == frames+1);
	assert(venus_benchmark_report(&b) == (frames > 1));
	assert(!venus_session_close(session));
}

/* Early EBDs must not let new pictures overwrite unconsumed tags. */
static void stream_lag(void)
{
	stream_start();
	for (unsigned i = 0; i < VENUS_SESSION_SLOTS; i++) {
		if (i) {
			again();
			now += 6000;
		}
		submit(i % INPUTS);
		ebd(i % INPUTS);
	}
	uint32_t first = b.input_tag[0];
	again();
	now += 10000;
	again();
	assert(b.sent == VENUS_SESSION_SLOTS && b.input_tag[0] == first);
	assert(!fbd(INPUTS, VENUS_HFI_SYNC, 33333, first, sample, sizeof(sample)));
	submit(INPUTS);
	again();
	now += 6000;
	submit(VENUS_SESSION_SLOTS % INPUTS);
	assert(b.input_tag[0] != first);
	assert(fbd(INPUTS+1, VENUS_HFI_SYNC, 66666, first, sample, sizeof(sample)) == VENUS_HFI_CORRUPT);
}

static void negatives(void)
{
	uint32_t pos;
	uint64_t hash, other;
	const uint8_t picture[] = { 0, 0, 1, 0x65, 0x88, 0x80 };
	const uint8_t header[] = { 0, 0, 1, 0x67, 0x42, 0x80 };
	const uint8_t bad[] = { 0, 0, 1, 0xe5, 0x88, 0x80 };
	const uint8_t multi[] = { 0, 0, 1, 0x65, 0x88, 0x80, 0, 0, 0, 1, 0x65, 0x77, 0x80 };
	const uint8_t sei[] = { 0, 0, 1, 6, 9, 0x80, 0, 0, 0, 1, 0x65, 0x88, 0x80, 0 };
	for (unsigned n = 0; n < 5; n++) assert(!venus_benchmark_vcl(picture, n, &pos, &hash));
	assert(!venus_benchmark_vcl(header, sizeof(header), &pos, &hash));
	assert(!venus_benchmark_vcl(bad, sizeof(bad), &pos, &hash));
	assert(!venus_benchmark_vcl(multi, 10, &pos, &hash));
	assert(venus_benchmark_vcl(picture, sizeof(picture), &pos, &hash) && pos == 3);
	assert(venus_benchmark_vcl(sei, sizeof(sei), &pos, &other) && pos == 10 && hash == other);
	assert(venus_benchmark_vcl(multi, sizeof(multi), &pos, &other) && pos == 3 && hash != other);
	prime();
	assert(!venus_benchmark_report(&b));
	assert(!fbd(INPUTS, 0, 0, 0, NULL, 0) && !b.received && b.empty == 1);
	assert(fbd(INPUTS+1, 0, 33333, b.input_tag[0], header, sizeof(header)) == VENUS_HFI_CORRUPT);
	prime();
	assert(fbd(INPUTS, 0, 33333, b.input_tag[1], picture, sizeof(picture)) == VENUS_HFI_CORRUPT);
	prime();
	assert(fbd(INPUTS, 0, 33334, b.input_tag[0], picture, sizeof(picture)) == VENUS_HFI_CORRUPT);
}

int main(void)
{
	pool = aligned_alloc(VP_HOST, VP_HOST);
	session = aligned_alloc(VP_HOST, VP_HOST);
	mem = aligned_alloc(VP_HOST, VENUS_HFI_SHARED_BYTES);
	table = aligned_alloc(VP_HOST, VENUS_POOL_TABLE_BYTES);
	ram = aligned_alloc(VP_HOST, RAM_BYTES);
	assert(pool && session && mem && table && ram);
	cq = mem + 72;
	mq = mem + 86;
	commands = mem + 114;
	messages = commands + 204800;
	start();
	b.limit = VENUS_BENCHMARK_MAX+1;
	assert(venus_benchmark_queue(&b, now, &kick) == VENUS_HFI_INVALID);
	bounded(0);
	bounded(1);
	movie(0);
	movie(1);
	movie(4500);
	stream_lag();
	start();
	b.paced = true;
	for (unsigned i = INPUTS; i < COUNT; i++) submit(i);
	submit(0);
	again();
	ebd(0);
	now += 32000;
	again();
	now += 1400;
	submit(1);
	now += 34000;
	again();
	ebd(1);
	submit(2);
	physical(false);
	physical(true);
	wait_vcl(true);
	wait_vcl(false);
	run(true, false);
	run(false, false);
	run(false, true);
	negatives();
	free(ram);
	free(table);
	free(mem);
	free(session);
	free(pool);
	puts("venus-benchmark: 120-frame probe, 4500-frame stream, tag FIFO, EOS and invalid outputs passed");
	return 0;
}
