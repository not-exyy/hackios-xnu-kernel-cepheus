/* Host tests for the SM8150 downstream wire format. See venus-hfi.md. */
#ifdef NDEBUG
#error "Run Venus HFI tests with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "venus-hfi.h"

enum { BASE = 0x18000000, SESSION = 0x4455, RING = 204800, QUEUE = 3137536 };
static uint32_t mem[QUEUE / 4];
static uint32_t rx[12288 / 4];

static void
test_transport(void)
{
	struct venus_hfi h;
	struct venus_hfi_cmd c;
	uint32_t kick = 99;
	uint32_t *cq = mem + 72, *mq = mem + 86, *dq = mem + 100;
	uint32_t *cmd = mem + 114, *msg = cmd + RING, *dbg = msg + RING;
	assert(VENUS_HFI_SHARED_BYTES == 3145728 && VENUS_HFI_QUEUE_BYTES == QUEUE);
	assert(venus_hfi_init(&h, mem, QUEUE - 1, BASE) == VENUS_HFI_INVALID);
	assert(venus_hfi_init(&h, mem, QUEUE, 0) == VENUS_HFI_INVALID);
	assert(venus_hfi_init(&h, mem, QUEUE, 1) == VENUS_HFI_INVALID);
	assert(venus_hfi_init(&h, mem, QUEUE, 0xfff00000) == VENUS_HFI_INVALID);
	assert(venus_hfi_init(&h, mem, QUEUE, 0x100000000ull) == VENUS_HFI_INVALID);
	assert(!venus_hfi_selftest(mem, QUEUE));
	memset(mem, 0xaa, sizeof(mem));
	assert(!venus_hfi_init(&h, mem, sizeof(mem), BASE));
	const uint32_t head[] = { 0, 456, 288, 56, 3, 3, 0, 0 };
	assert(!memcmp(mem, head, sizeof(head)) && !memcmp(mem + 8, "msm_v4l2_vidc", 14));
	for (unsigned i = 0; i < 3; i++) {
		uint32_t want[] = { 1, BASE + 456 + i * 819200, 0x01010000 + i,
		    RING, 0, 0, 1, 1, i != 2, 0, 0, 0, 0, 0 };
		assert(!memcmp(cq + 14*i, want, sizeof(want)));
	}
	assert(cmd[0] == 0xaaaaaaaa);
	assert(!venus_hfi_sys_init(&c));
	cq[12] = cq[13] = RING-1;
	assert(!venus_hfi_send(&h, &c, &kick) && kick == 1 && cq[13] == 2);
	assert(cmd[RING-1] == 12 && cmd[0] == 0x10001 && cmd[1] == 1);
	cq[12] = 5; /* exactly three free words, one must remain unused */
	assert(venus_hfi_send(&h, &c, &kick) == VENUS_HFI_AGAIN && !kick);
	assert(cq[9] == 1 && cq[13] == 2 && cmd[2] == 0xaaaaaaaa);
	cq[12] = 6;
	cq[8] = 0;
	assert(!venus_hfi_send(&h, &c, &kick) && !kick && !cq[9] && cq[13] == 5);
	cq[12] = RING;
	assert(venus_hfi_send(&h, &c, &kick) == VENUS_HFI_CORRUPT);
	cq[12] = 0;
	c.word[0] = 68;
	assert(venus_hfi_send(&h, &c, &kick) == VENUS_HFI_INVALID);
	assert(venus_hfi_receive(&h, 0, rx, sizeof(rx), &kick) == VENUS_HFI_INVALID);
	assert(venus_hfi_receive(&h, 1, rx, sizeof(rx), &kick) == VENUS_HFI_AGAIN);
	assert(!kick && mq[8] == 1);
	mq[12] = RING-2;
	mq[13] = 6;
	mq[9] = 1;
	msg[RING-2] = 16;
	msg[RING-1] = 0x221001;
	msg[0] = msg[4] = SESSION;
	msg[1] = msg[5] = 0;
	msg[2] = 16;
	msg[3] = 0x221002;
	assert(venus_hfi_receive(&h, 1, rx, 15, &kick) == VENUS_HFI_SPACE);
	assert(!kick && mq[12] == RING-2);
	assert(!venus_hfi_receive(&h, 1, rx, 16, &kick));
	assert(kick && mq[12] == 2 && mq[8] == 0);
	assert(rx[0] == 16 && rx[1] == 0x221001 && rx[2] == SESSION && !rx[3]);
	assert(!venus_hfi_receive(&h, 1, rx, 16, &kick));
	assert(mq[12] == 6 && mq[8] == 1 && rx[1] == 0x221002);
	dq[13] = 3072;
	dbg[0] = sizeof(rx);
	dbg[3071] = 0x1234;
	assert(!venus_hfi_receive(&h, 2, rx, sizeof(rx), &kick));
	assert(!kick && dq[12] == dq[13] && !dq[8] && rx[3071] == 0x1234);
	assert(venus_hfi_receive(&h, 2, rx, sizeof(rx), &kick) == VENUS_HFI_AGAIN && !dq[8]);

	mq[13] = 10;
	uint32_t bad[] = { 0, 4, 9, 20, 12292, 0xffffffff };
	for (unsigned i = 0; i < sizeof(bad)/sizeof(*bad); i++) {
		msg[6] = bad[i];
		assert(venus_hfi_receive(&h, 1, rx, sizeof(rx), &kick) == VENUS_HFI_CORRUPT);
		assert(!kick && mq[12] == 6);
	}
	for (unsigned i = 0; i < 14; i++) {
		if (i >= 5 && i < 12)
			continue;
		uint32_t old = mq[i];
		mq[i] = 0xffffffff;
		assert(venus_hfi_receive(&h, 1, rx, sizeof(rx), &kick) == VENUS_HFI_CORRUPT);
		mq[i] = old;
	}
}

#define EXPECT(...) do { \
	const uint32_t expected[] = { __VA_ARGS__ }; \
	assert(sizeof(expected) == c.word[0] && !memcmp(c.word, expected, sizeof(expected))); \
} while (0)

static void
test_commands(void)
{
	struct venus_hfi_cmd c;
	assert(!venus_hfi_image_version(&c));
	EXPECT(16, 0x10006, 1, 6);
	assert(!venus_hfi_host_power(&c));
	EXPECT(24, 0x10005, 1, 5, 0, 0);
	assert(!venus_hfi_error_log(&c));
	EXPECT(28, 0x10005, 1, 1, 0x18, 1, 0);
	assert(!venus_hfi_control(&c, SESSION, VENUS_HFI_OPEN));
	EXPECT(20, 0x10007, SESSION, 1, 2);
	static const uint32_t avc[][5] = {
		{32, 0x1001, 2, 1280, 720}, {32, 0x1001, 1, 1280, 720},
		{28, 0x1003, 1, 2}, {28, 0x2001, 2, 1966080}, {28, 0x1005, 1, 512},
		{28, 0x02005002, 1, 1}, {24, 0x100b, 1}, {24, 0x02005004, 0x01000003},
		{28, 0x02006001, 6000000, 255}, {28, 0x02006003, 29, 0},
		{24, 0x02006002, 1}, {24, 0x02006008, 1}, {24, 0x1017, 2},
		{24, 0x1015, 2}, {24, 0x200600e, 1}, {24, 0x2002, 2}
	};
	assert(VENUS_HFI_AVC_STEPS == sizeof(avc) / sizeof(*avc));
	for (unsigned i = 0; i < VENUS_HFI_AVC_STEPS; i++) {
		assert(!venus_hfi_avc(&c, SESSION, i, 6000000, 2));
		assert(c.word[0] == avc[i][0] && c.word[1] == 0x11001);
		assert(c.word[2] == SESSION && c.word[3] == 1);
		assert(!memcmp(c.word + 4, avc[i] + 1, avc[i][0] - 16));
	}
	assert(venus_hfi_avc(&c, SESSION, VENUS_HFI_AVC_STEPS, 6000000, 2));
	assert(venus_hfi_avc(&c, SESSION, 1, 30000000, 2));
	assert(venus_hfi_avc(&c, SESSION, 1, 6000000, 0));
	assert(!venus_hfi_control(&c, SESSION, VENUS_HFI_GET_REQUIREMENTS));
	EXPECT(20, 0x211009, SESSION, 1, 0x202001);
	assert(!venus_hfi_count(&c, SESSION, VENUS_HFI_INPUT, 6, 4));
	EXPECT(32, 0x11001, SESSION, 1, 0x201001, 1, 6, 4);
	assert(venus_hfi_count(&c, SESSION, VENUS_HFI_OUTPUT, 4, 5));
	assert(!venus_hfi_internal(&c, SESSION, VENUS_HFI_SCRATCH, BASE, 8192, 0));
	EXPECT(36, 0x11002, SESSION, 6, 8192, 0, 8192, 1, BASE);
	assert(!venus_hfi_internal(&c, SESSION, VENUS_HFI_SCRATCH, BASE, 8192, 1));
	EXPECT(36, 0x21100b, SESSION, 6, 8192, 0, 1, 1, BASE);
	assert(venus_hfi_internal(&c, SESSION, VENUS_HFI_INPUT, BASE, 8192, 1));
	assert(!venus_hfi_control(&c, SESSION, VENUS_HFI_REQUEST_IDR));
	EXPECT(20, 0x11001, SESSION, 1, 0x2006004);
	assert(!venus_hfi_control(&c, SESSION, VENUS_HFI_FLUSH));
	EXPECT(16, 0x211008, SESSION, 0x1000004);
	assert(venus_hfi_control(&c, 0, VENUS_HFI_LOAD));
	const enum venus_hfi_control ops[] = { VENUS_HFI_LOAD, VENUS_HFI_START, VENUS_HFI_STOP,
	    VENUS_HFI_UNLOAD, VENUS_HFI_END, VENUS_HFI_ABORT };
	const uint32_t ids[] = { 0x211001, 0x211002, 0x211003, 0x21100c, 0x10008, 0x210001 };
	for (unsigned i = 0; i < sizeof(ops)/sizeof(*ops); i++) {
		assert(!venus_hfi_control(&c, SESSION, ops[i]));
		EXPECT(12, ids[i], SESSION);
	}
}

static void
test_planes(void)
{
	enum { YS = 1344, US = 1408, YB = 719 * YS + 1280, UB = 359 * US + 1280 };
	static uint8_t src[YS * 1080], uv[UB], out[1417216 + 1];
	assert(VENUS_HFI_UV_OFFSET == 942080 && VENUS_HFI_NV12_BYTES == 1417216);
	memset(out, 0x55, sizeof(out));
	memset(src, 0xde, sizeof(src));
	memset(uv, 0xde, sizeof(uv));
	for (unsigned i = 0; i < 720; i++)
		memset(src + YS * i, i & 255, 1280);
	for (unsigned i = 0; i < 360; i++) {
		memset(uv + US * i, (255 - i) & 255, 1280);
		memcpy(src + YS * (720 + i), uv + US * i, 1280);
	}
	assert(venus_hfi_pack_planes(out, sizeof(out), src, YB-1, YS, uv, UB, US));
	assert(venus_hfi_pack_planes(out, sizeof(out), src, YB, YS, uv, UB-1, US));
	assert(venus_hfi_pack_planes(out, sizeof(out), src, YB, YS, uv, UB, 1279));
	assert(venus_hfi_pack_planes(out, sizeof(out), src, YB, ~0u, uv, UB, US));
	assert(venus_hfi_pack_planes(out, sizeof(out), src, YB, YS, out + 1280, UB, US));
	assert(venus_hfi_pack_planes(out, 1417215, src, YB, YS, uv, UB, US));
	assert(venus_hfi_pack_nv12(out, sizeof(out), src, 0, ~0u));
	assert(out[0] == 0x55);
	for (unsigned i = 0; i < 2; i++) {
		if (i)
			assert(!venus_hfi_pack_nv12(out, sizeof(out), src, sizeof(src), YS));
		else
			assert(!venus_hfi_pack_planes(out, sizeof(out), src, YB, YS, uv, UB, US));
		for (unsigned j = 0; j < 720; j++)
			assert(!memcmp(out + 1280*j, src + YS*j, 1280));
		for (unsigned j = 0; j < 360; j++)
			assert(!memcmp(out + 942080 + 1280*j, uv + US*j, 1280));
		for (unsigned j = 921600; j < 942080; j++)
			assert(!out[j]);
		for (unsigned j = 1402880; j < 1413120; j++)
			assert(out[j] == 128);
		for (unsigned j = 1413120; j < 1417216; j++)
			assert(!out[j]);
		assert(out[1417216] == 0x55);
	}
}

static void
test_responses(void)
{
	struct venus_hfi_reply r;
	uint32_t init[] = { 28, 0x20001, 0, 1, 0x1009, 0xff, 0x12 };
	assert(!venus_hfi_decode(&r, init, sizeof(init)));
	assert(!r.error && r.encoder_mask == 0x12 && !r.session);
	init[6] = 0;
	assert(!venus_hfi_decode(&r, init, sizeof(init)) && !r.encoder_mask);
	init[3] = 0;
	assert(venus_hfi_decode(&r, init, sizeof(init)) == VENUS_HFI_CORRUPT);
	init[2] = 3;
	assert(!venus_hfi_decode(&r, init, sizeof(init)) && r.error == 3);
	uint32_t version[36] = { 144, 0x2000a, 1, 6, 0x43444956 };
	assert(!venus_hfi_decode(&r, version, sizeof(version)) && r.type == VENUS_HFI_SYS_PROPERTY);
	uint32_t event[] = { 28, 0x21001, SESSION, 2, 0x1007, 0x1001, 0 };
	assert(!venus_hfi_decode(&r, event, sizeof(event)));
	assert(r.session == SESSION && r.event == 2 && r.error == 0x1007 && r.data2 == 0x1001);
	uint32_t open[] = { 24, 0x20006, SESSION, 0, 0, 0 };
	assert(!venus_hfi_decode(&r, open, sizeof(open)) && r.session == SESSION && !r.error);
	uint32_t req[] = { 84, 0x221009, SESSION, 1, 0x202001,
	    1, 1417216, 0, 3, 4, 6, 1, 4096,
	    6,   32768, 0, 1, 1, 1, 1, 8192 };
	assert(!venus_hfi_decode(&r, req, sizeof(req)) && r.present == 0x42);
	assert(r.req[1].bytes == 1417216 && r.req[1].minimum == 3 &&
	    r.req[1].min_host == 4 && r.req[1].actual == 6 && r.req[6].alignment == 8192);
	req[13] = 1;
	assert(venus_hfi_decode(&r, req, sizeof(req)) == VENUS_HFI_CORRUPT);
	req[13] = 0xffffffff;
	assert(venus_hfi_decode(&r, req, sizeof(req)) == VENUS_HFI_UNSUPPORTED);
	req[0] -= 4;
	assert(venus_hfi_decode(&r, req, req[0]) == VENUS_HFI_CORRUPT);
	uint32_t done[] = { 16, 0x221002, SESSION, 0x1006 };
	assert(!venus_hfi_decode(&r, done, sizeof(done)) && r.error == 0x1006);
	done[2] = 0;
	assert(venus_hfi_decode(&r, done, sizeof(done)) == VENUS_HFI_CORRUPT);
	uint32_t release[] = { 24, 0x22100c, SESSION, 0, 1, BASE };
	assert(!venus_hfi_decode(&r, release, sizeof(release)) && r.iova == BASE);
}

static void
test_stream(void)
{
	struct venus_hfi_cmd c;
	struct venus_hfi_reply r;
	assert(venus_hfi_empty(&c, SESSION, BASE, 1417215, 1, 0, 0));
	assert(venus_hfi_fill(&c, SESSION, 0xfffff000, 4097, 1));
	assert(venus_hfi_fill(&c, SESSION, 0x100000000ull, 4096, 1));
	assert(venus_hfi_fill(&c, SESSION, BASE, 0, 1));
	assert(!venus_hfi_empty(&c, SESSION, BASE, 4096, 0, 0, 1));
	EXPECT(64, 0x211004, SESSION, 0, 0, 0, 1, 0, 0, 4096, 0, 0, 0, BASE, BASE, 0);
	assert(!venus_hfi_empty(&c, SESSION, BASE, 1417216, 17, 0x200000123ull, 0));
	EXPECT(64, 0x211004, SESSION, 0, 2, 0x123, 0, 0, 0, 1417216, 1417216, 0,
	    17, BASE, 0, 0);
	uint32_t ebd[21] = { 80, 0x221007, SESSION, 0, 0, 0, 17, BASE };
	assert(!venus_hfi_decode(&r, ebd, 80) && venus_hfi_matches(&r, &c));
	r.input_tag++;
	assert(!venus_hfi_matches(&r, &c));
	ebd[19] = 1;
	assert(venus_hfi_decode(&r, ebd, 80) == VENUS_HFI_CORRUPT);
	ebd[0] = 84;
	ebd[20] = 4;
	assert(!venus_hfi_decode(&r, ebd, 84) && r.picture == 4);
	assert(!venus_hfi_fill(&c, SESSION, BASE, 65536, 27));
	EXPECT(44, 0x211005, SESSION, 0, 0, 65536, 0, 27, BASE, 0, 0);
	uint32_t fbd[] = { 76, 0x221008, SESSION, 2, 0x123, 0, 0x30, 0, 0,
	    0, 128, 65536, 63000, 17, 27, 4, BASE, 0, 0 };
	assert(!venus_hfi_decode(&r, fbd, sizeof(fbd)) && venus_hfi_matches(&r, &c));
	assert(r.timestamp_us == 0x200000123ull && r.flags == (VENUS_HFI_SYNC | VENUS_HFI_END_FRAME));
	assert(!r.error && r.input_tag == 17 && r.offset == 128 && r.filled == 63000);
	r.session++;
	assert(!venus_hfi_matches(&r, &c));
	for (unsigned i = 0; i < 3; i++) {
		const unsigned where[] = { 11, 14, 16 };
		fbd[where[i]]++;
		assert(!venus_hfi_decode(&r, fbd, sizeof(fbd)) && !venus_hfi_matches(&r, &c));
		fbd[where[i]]--;
	}
	fbd[12] = 65409;
	assert(venus_hfi_decode(&r, fbd, sizeof(fbd)) == VENUS_HFI_CORRUPT);
	fbd[10] = ~0u;
	assert(venus_hfi_decode(&r, fbd, sizeof(fbd)) == VENUS_HFI_CORRUPT);
	fbd[10] = fbd[12] = 0;
	for (unsigned size = 0; size < sizeof(fbd); size++) {
		fbd[0] = size;
		assert(venus_hfi_decode(&r, fbd, size) == VENUS_HFI_CORRUPT);
	}
}

int
main(void)
{
	test_transport();
	test_commands();
	test_planes();
	test_responses();
	test_stream();
	puts("Venus HFI 4xx host fixtures passed");
	return 0;
}
