/* Offline peer fixtures only. No MMIO, firmware, IOMMU mappings or bitstream. */
#ifdef NDEBUG
#error "Run Venus session tests with assertions enabled"
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "venus-session.h"

enum { SID = 0x8723, BASE = 0x25800000, DATA = 0x26000000, STEP = 0x200000 };
static struct venus_session s;
static struct venus_hfi_reply reply;
static const struct venus_session_config config = { BASE, SID, 6000000, 1, 4, 5 };
static uint32_t mem[VENUS_HFI_SHARED_BYTES / 4], rx[VENUS_HFI_RX_BYTES / 4], kick;
static uint32_t *const cq = mem + 72, *const mq = mem + 86;
static uint32_t *const commands = mem + 114, *const messages = mem + 114 + 204800;

static int step(void)
{
	return venus_session_step(&s, rx, sizeof(rx), &reply, &kick);
}

static void reset(void)
{
	struct venus_hfi h;
	memset(mem, 0, sizeof(mem));
	assert(!venus_hfi_init(&h, mem, sizeof(mem), BASE));
	assert(!venus_session_init(&s, &h, &config));
	assert(s.state == VENUS_SYS && !s.expected && !cq[13] && !s.cp_persist);
}

static const uint32_t *consume(uint32_t type)
{
	assert(kick && cq[13] > cq[12]);
	const uint32_t *p = commands + cq[12];
	assert(p[0] == (cq[13] - cq[12]) * 4 && p[1] == type);
	assert(p[2] == (type == 0x10001 ? 1u : SID));
	cq[12] = cq[13];
	return p;
}

static const uint32_t *send_cmd(uint32_t type)
{
	assert(!step() && !reply.type);
	return consume(type);
}

static int inject(const uint32_t *packet, uint32_t bytes)
{
	assert(packet[0] == bytes && !(bytes & 3) && mq[12] == mq[13]);
	assert(mq[13] + bytes / 4 < 204800);
	memcpy(messages + mq[13], packet, bytes);
	mq[13] += bytes / 4;
	return step();
}

#define MESSAGE(...) inject((const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}))

static void open_session(void)
{
	reset();
	assert(send_cmd(0x10001)[0] == 12);
	for (int i = 0; i < 10; i++)
		assert(step() == VENUS_HFI_AGAIN && !kick && s.state == VENUS_SYS);
	assert(venus_session_queue(&s, 0, 0, 0, &kick) == VENUS_HFI_INVALID);
	assert(!MESSAGE(28, 0x20001, 0, 1, 0x1009, 0, 2));
	assert(s.state == VENUS_OPEN && !s.expected);
	assert(send_cmd(0x10007)[4] == 2);
	assert(!MESSAGE(24, 0x20006, SID, 0, 0, 0));
	assert(s.state == VENUS_SETUP);
}

static void request_buffers(void)
{
	open_session();
	/* Back pressure must not skip the first property. */
	cq[12] = cq[13] + 1;
	assert(step() == VENUS_HFI_AGAIN && !s.cursor && !kick && cq[9]);
	cq[12] = cq[13];
	for (unsigned i = 0; i < VENUS_HFI_AVC_STEPS; i++) {
		const uint32_t *p = send_cmd(0x11001);
		assert(p[3] == 1 && s.state == VENUS_SETUP);
		if (!i)
			assert(p[4] == 0x1001 && p[6] == 1280 && p[7] == 720);
	}
	for (unsigned i = 1; i <= 2; i++) {
		const uint32_t *p = send_cmd(0x11001);
		assert(p[4] == 0x201001 && p[5] == i && p[6] == 3+i && p[7] == 4);
	}
	assert(send_cmd(0x211009)[4] == 0x202001);
	assert(s.state == VENUS_REQUIREMENTS && step() == VENUS_HFI_AGAIN);
}

static void bind_buffers(void)
{
	request_buffers();
	assert(!MESSAGE(148, 0x221009, SID, 1, 0x202001,
	    1, 1382400, 0, 4, 4, 4, 1, 4096,
	    2,  300000, 0, 4, 4, 5, 0, 4096,
	    4,   16384, 0, 1, 1, 1, 1, 4096,
	    6,    8192, 0, 1, 1, 1, 1, 8192));
	assert(s.state == VENUS_BIND && s.count == 11 && step() == VENUS_HFI_AGAIN);
	assert(s.slot[0].minimum_bytes == 1417216 && s.slot[4].minimum_bytes == 300000);
	assert(s.slot[9].type == VENUS_HFI_SCRATCH && s.slot[10].type == VENUS_HFI_PERSIST);
	assert(venus_session_bind(&s, 10, VENUS_CP_IOVA, VENUS_CP_BYTES) == VENUS_HFI_INVALID);
	assert(venus_session_bind(&s, 0, BASE-4096, STEP));
	assert(venus_session_bind(&s, 0, BASE+0x2ff000, STEP));
	assert(venus_session_bind(&s, 0, 0xdff00000u, STEP));
	assert(venus_session_bind(&s, 0, 0x126000000ull, STEP));
	assert(venus_session_bind(&s, 0, DATA, 1384448));
	assert(venus_session_bind(&s, 0, DATA+1, STEP));
	assert(venus_session_bind(&s, 0, DATA, STEP-1));
	assert(venus_session_bind(&s, 9, DATA+4096, STEP));
	assert(!s.bound);
	for (unsigned i = 0; i < s.count; i++) {
		if (i) {
			assert(venus_session_bind(&s, i, DATA, STEP));
			assert(venus_session_bind(&s, i, DATA+i*STEP-8192, STEP));
		}
		assert(s.state == VENUS_BIND && step() == VENUS_HFI_AGAIN);
		assert(!venus_session_bind(&s, i, DATA+i*STEP, STEP));
		assert(venus_session_bind(&s, i, DATA+i*STEP, STEP));
	}
	assert(s.state == VENUS_OUTPUT_SIZE);
	const uint32_t *p = send_cmd(0x11001);
	assert(p[4] == 0x20100c && p[5] == 2 && p[6] == STEP);
	assert(s.state == VENUS_REGISTER);
	for (unsigned i = 9; i < 11; i++) {
		p = send_cmd(0x11002);
		assert(p[3] == (i == 9 ? 6u : 4u) && p[8] == DATA+i*STEP);
	}
	assert(s.state == VENUS_LOAD);
	send_cmd(0x211001);
	assert(s.expected == VENUS_HFI_LOAD_DONE && step() == VENUS_HFI_AGAIN);
	assert(!MESSAGE(16, 0x221001, SID, 0));
	send_cmd(0x211002);
	for (int i = 0; i < 10; i++)
		assert(s.state == VENUS_START && step() == VENUS_HFI_AGAIN);
	assert(venus_session_queue(&s, 0, 0, 0, &kick) == VENUS_HFI_INVALID);
}

static void start(void)
{
	bind_buffers();
	assert(!MESSAGE(16, 0x221002, SID, 0));
	assert(s.state == VENUS_RUNNING && !s.expected && step() == VENUS_HFI_AGAIN);
}

static int empty_done(unsigned slot)
{
	const uint32_t *p = s.slot[slot].pending.word;
	uint32_t pkt[20] = { 80, 0x221007, SID, 0, 0, 0, p[12], p[13] };
	return inject(pkt, sizeof(pkt));
}

static int fill_done(unsigned slot, uint64_t pts, uint32_t flags, uint32_t filled)
{
	const uint32_t *p = s.slot[slot].pending.word;
	return MESSAGE(76, 0x221008, SID, (uint32_t)(pts >> 32), (uint32_t)pts, 0,
	    flags, 0, 0, 0, 0, p[5], filled, 0, p[7], 1, p[8], 0, 0);
}

static void close_session(void)
{
	assert(!venus_session_close(&s));
	send_cmd(0x211008);
	assert(!fill_done(5, 0, 0, 0));
	assert(s.expected == VENUS_HFI_FLUSH_DONE);
	assert(!MESSAGE(20, 0x221006, SID, 0, 0x1000004));
	send_cmd(0x211003);
	assert(!MESSAGE(16, 0x221003, SID, 0));
	send_cmd(0x21100c);
	assert(!MESSAGE(16, 0x22100a, SID, 0));
	for (unsigned i = 9; i < 11; i++) {
		const uint32_t *p = send_cmd(0x21100b);
		uint32_t expected = s.cp_persist && i == 10 ? VENUS_CP_IOVA : DATA+i*STEP;
		assert(p[6] == 1 && p[8] == expected && step() == VENUS_HFI_AGAIN);
		assert(!MESSAGE(24, 0x22100c, SID, 0, 1, expected));
	}
	send_cmd(0x10008);
	assert(s.state == VENUS_END && step() == VENUS_HFI_AGAIN);
	assert(!MESSAGE(16, 0x20007, SID, 0));
	assert(s.state == VENUS_CLOSED && step() == VENUS_HFI_INVALID);
}

static void test_cp_persist(void)
{
	uint32_t req[] = {148, 0x221009, SID, 1, 0x202001,
	    1, 1413120, 0, 3, 0, 4, 1, 256,
	    2,  691200, 0, 5, 0, 5, 1, 256,
	    6,    8192, 0, 1, 0, 1, 1, 1,
	    4,   64768, 0, 1, 0, 1, 1, 256};
	/* One mutation per fresh requirements exchange. */
	static const unsigned invalid[][2] = {
		{29, 7}, {21, 5}, {30, 0}, {30, 65537}, {31, 65537},
		{32, 2}, {33, 2}, {34, 0}, {34, 2}, {36, 0x2000000}
	};
	for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); i++) {
		request_buffers();
		s.cp_persist = true;
		unsigned idx = invalid[i][0], saved = req[idx];
		req[idx] = invalid[i][1];
		assert(inject(req, sizeof(req)) == VENUS_HFI_UNSUPPORTED && s.state == VENUS_FAILED);
		req[idx] = saved;
	}
	request_buffers();
	s.cp_persist = true;
	assert(!inject(req, sizeof(req)) && s.state == VENUS_BIND && s.count == 11);
	assert(venus_session_bind(&s, 9, VENUS_CP_IOVA, VENUS_CP_BYTES) == VENUS_HFI_INVALID);
	assert(venus_session_bind(&s, 10, DATA+10*STEP, VENUS_CP_BYTES) == VENUS_HFI_INVALID);
	assert(venus_session_bind(&s, 10, VENUS_CP_IOVA+4096, VENUS_CP_BYTES) == VENUS_HFI_INVALID);
	assert(venus_session_bind(&s, 10, VENUS_CP_IOVA, VENUS_CP_BYTES+4096) == VENUS_HFI_INVALID);
	assert(!s.bound && !venus_session_bind(&s, 10, VENUS_CP_IOVA, VENUS_CP_BYTES));
	for (unsigned i = 0; i < 10; i++) assert(!venus_session_bind(&s, i, DATA+i*STEP, STEP));
	send_cmd(0x11001);
	assert(send_cmd(0x11002)[8] == DATA+9*STEP);
	const uint32_t *p = send_cmd(0x11002);
	assert(p[3] == 4 && p[4] == 65536 && p[6] == 65536 && p[8] == 0x01000000);
	send_cmd(0x211001);
	assert(!MESSAGE(16, 0x221001, SID, 0));
	send_cmd(0x211002);
	assert(!MESSAGE(16, 0x221002, SID, 0));
	assert(!venus_session_queue(&s, 5, 0, 0, &kick));
	consume(0x211005);
	close_session();
}

static void test_lifecycle(void)
{
	start();
	assert(!venus_session_queue(&s, 5, 0, 0, &kick));
	consume(0x211005);
	assert(!venus_session_queue(&s, 4, 0, 0, &kick));
	consume(0x211005);
	assert(!fill_done(4, 0, VENUS_HFI_CODEC_CONFIG, 42));
	assert(reply.filled == 42 && !s.have_output);
	uint64_t pts = 0x100000007ull;
	for (unsigned i = 0; i < 30; i++, pts += 33333) {
		assert(!venus_session_queue(&s, 4, 0, 0, &kick));
		consume(0x211005);
		assert(!venus_session_queue(&s, 0, pts, 0, &kick));
		const uint32_t *p = consume(0x211004);
		assert(p[4] == 1 && p[5] == (uint32_t)pts && p[10] == 1417216);
		assert(venus_session_queue(&s, 0, pts, 0, &kick) == VENUS_HFI_AGAIN);
		assert(venus_session_queue(&s, 1, pts, 0, &kick) == VENUS_HFI_INVALID);
		if (i & 1)
			assert(!empty_done(0));
		assert(!fill_done(4, pts, 0x10, 123));
		assert(reply.timestamp_us == pts && reply.filled == 123 && reply.iova == DATA+4*STEP);
		if (!(i & 1))
			assert(!empty_done(0));
	}
	assert(!venus_session_queue(&s, 0, 0, 1, &kick));
	const uint32_t *p = consume(0x211004);
	assert(s.state == VENUS_DRAINING && p[6] == 1 && !p[10]);
	assert(!empty_done(0));
	assert(venus_session_queue(&s, 0, pts, 0, &kick) == VENUS_HFI_INVALID);
	assert(!venus_session_queue(&s, 4, 0, 0, &kick));
	consume(0x211005);
	assert(!fill_done(4, 0, VENUS_HFI_EOS, 0) && s.state == VENUS_EOS);
	close_session();
}

static void test_errors(void)
{
	struct venus_hfi h;
	struct venus_session_config c = config;
	assert(!venus_hfi_init(&h, mem, sizeof(mem), BASE));
	s.hfi = h;
	s.config = config;
	assert(!venus_session_init(&s, &s.hfi, &s.config));
	assert(s.config.session == SID && s.hfi.base == mem);
	c.queues_iova += 4096;
	assert(venus_session_init(&s, &h, &c));
	assert(!venus_hfi_init(&h, mem, sizeof(mem), 0xdfe00000u));
	c.queues_iova = h.iova;
	assert(venus_session_init(&s, &h, &c));

	reset();
	/* Even a well-formed unsolicited ACK cannot advance the session. */
	assert(MESSAGE(28, 0x20001, 0, 1, 0x1009, 0, 2) == VENUS_HFI_CORRUPT);
	assert(s.state == VENUS_FAILED && step() == VENUS_HFI_INVALID);
	reset();
	send_cmd(0x10001);
	assert(MESSAGE(28, 0x20001, 0, 1, 0x1009, 2, 0) == VENUS_HFI_UNSUPPORTED);
	assert(s.state == VENUS_FAILED);
	open_session();
	assert(MESSAGE(28, 0x21001, SID, 2, 0x1007, 0, 0) == VENUS_HFI_CORRUPT);
	assert(s.state == VENUS_FAILED && reply.error == 0x1007);
	request_buffers();
	assert(MESSAGE(84, 0x221009, SID+1, 1, 0x202001, 1, 1000000, 0, 4, 4, 4, 0, 0,
	    2, 300000, 0, 4, 4, 5, 0, 0) == VENUS_HFI_CORRUPT);
	assert(s.state == VENUS_FAILED);
	request_buffers();
	assert(MESSAGE(84, 0x221009, SID, 1, 0x202001, 1, 1000000, 0, 4, 4, 4, 0, 0,
	    2, 300000, 0, 4, 4, 6, 0, 0) == VENUS_HFI_UNSUPPORTED);
	assert(s.state == VENUS_FAILED);
	request_buffers();
	assert(MESSAGE(116, 0x221009, SID, 1, 0x202001, 1, 1000000, 0, 4, 4, 4, 0, 0,
	    2, 300000, 0, 4, 4, 5, 0, 0, 8, 4096, 0, 1, 1, 0xffffffff, 0, 0)
	    == VENUS_HFI_UNSUPPORTED);
	assert(s.state == VENUS_FAILED);
	bind_buffers();
	assert(MESSAGE(16, 0x221002, SID, 0x1006) == VENUS_HFI_CORRUPT);
	assert(s.state == VENUS_FAILED && reply.error == 0x1006);
	start();
	assert(!venus_session_queue(&s, 4, 0, 0, &kick));
	const uint32_t *p = consume(0x211005);
	assert(MESSAGE(76, 0x221008, SID, 0, 0, 0, 0, 0, 0, 0, 0, p[5], 0,
	    0, p[7]+1, 0, p[8], 0, 0) == VENUS_HFI_CORRUPT);
	assert(s.state == VENUS_FAILED && s.slot[4].pending.word[0] == 44);
	start();
	assert(!venus_session_queue(&s, 4, 0, 0, &kick));
	consume(0x211005);
	assert(fill_done(4, 0, 0x200, 0) == VENUS_HFI_UNSUPPORTED);
	assert(s.state == VENUS_FAILED && s.slot[4].pending.word[0] == 44);
	start();
	assert(!venus_session_queue(&s, 5, 0, 0, &kick));
	consume(0x211005);
	assert(!venus_session_close(&s));
	send_cmd(0x211008);
	assert(MESSAGE(20, 0x221006, SID, 0, 0x1000004) == VENUS_HFI_CORRUPT);
	assert(s.state == VENUS_FAILED);
}

int main(void)
{
	test_lifecycle();
	test_cp_persist();
	test_errors();
	puts("Venus session peer fixtures passed (offline, no hardware)");
	return 0;
}
