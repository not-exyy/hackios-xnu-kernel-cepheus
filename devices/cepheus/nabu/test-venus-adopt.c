/* Host only. Link venus-hfi.c and venus-session.c. The real boot client
 * runs against RAM registers and a simulated coherent firmware peer. */
#ifdef NDEBUG
#error "Assertions required"
#endif
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "venus-session.h"

typedef uintptr_t vm_offset_t;
enum { PAGE_SIZE = 16384, VM_WIMG_IO = 7 };
static bool leaving, valid, coherent;
struct venus_smmu_token { uint64_t generation; uint32_t slot, bank; };
static struct venus_smmu_token token = {42, 4, 9};
static bool venus_smmu_confirm(const struct venus_smmu_token *t) { return valid && t == &token; }
enum { VENUS_PAS_RUNNING = 2, VENUS_PAS_VIDEO_VAR = 0xc08 };
struct venus_pas { unsigned state, operation, status, answer; };
static struct venus_pas pas = {VENUS_PAS_RUNNING, VENUS_PAS_VIDEO_VAR, 0, 0};
static struct venus_pas *venus_pas_owner = &pas;

static uint32_t arena[(VENUS_HFI_SHARED_BYTES + PAGE_SIZE) / 4];
static uint32_t *ram;
static uint32_t regs[3][PAGE_SIZE / 4];
static uint32_t rd(vm_offset_t a) { return *(uint32_t *)a; }
static void wr(vm_offset_t a, uint32_t value);
static uint64_t now_us(void) { return 0; }
static void sleep_us(uint32_t n) { (void)n; assert(0); }
static void darwin_barrier(void) {}
static vm_offset_t ml_io_map_unmappable(uintptr_t, size_t, unsigned);
static void ml_io_unmap(vm_offset_t a, size_t n) { assert(a && n == PAGE_SIZE); }
static void darwin_cache_flush(uintptr_t a, uintptr_t b) { assert(a && b > a); }
static void darwin_cache_invalidate(uintptr_t a, uintptr_t b) { assert(a && b > a); }
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
#include "venus-boot.h"
#include "venus-adopt.h"

static struct venus_boot boot;
static struct venus_session session, other;
static struct venus_session_config cfg = { VENUS_IOVA_FIRST, 0x1234, 6000000, 1, 4, 4 };
static uint32_t *cmd, *msg, *dbg;
static uint32_t kick, notifications, confirms, reject_at;
static const uint32_t ack[] = {28, VENUS_HFI_SYS_INIT_DONE, 0, 1, 0x1009, 0, 0x82};
static const uint32_t text[] = {28, VENUS_HFI_SYS_DEBUG, 0, 3, 0, 0, 0x434241};
static bool extra;
static vm_offset_t ml_io_map_unmappable(uintptr_t pa, size_t n, unsigned type)
{
	assert(n == PAGE_SIZE && type == VM_WIMG_IO && (pa == VB_CS || pa == VB_IC || pa == VB_WR));
	return (vm_offset_t)regs[pa == VB_CS ? 0 : pa == VB_IC ? 1 : 2];
}
static void wr(vm_offset_t a, uint32_t value)
{
	*(uint32_t *)a = value;
	if (a == boot.cs + VB_INIT) {
		assert(value == 1 && !ram[VB_CMD_WRITE]);
		regs[0][VB_STATUS / 4] = 1;
	}
	if (a == boot.ic + VB_SOFT) {
		assert(value == VB_H2A && ram[VB_CMD_WRITE] == 3 && !notifications++);
		assert(cmd[0] == 12 && cmd[1] == 0x10001 && cmd[2] == 1);
		ram[VB_CMD_READ] = 3;
		memcpy(msg, ack, sizeof(ack));
		ram[VB_MSG_WRITE] = 7;
		if (extra) {
			msg[7] = 8; msg[8] = VENUS_HFI_SYS_IDLE; ram[VB_MSG_WRITE] = 9;
			memcpy(dbg, text, sizeof(text)); ram[VB_DBG_WRITE] = 7;
		}
	}
}
static bool shared(const struct venus_smmu_token *t, const volatile uint32_t *uc, uint32_t bytes)
{
	assert(t == &token && bytes == VENUS_HFI_SHARED_BYTES);
	return ++confirms != reject_at && coherent && uc == ram;
}
static void start(bool more)
{
	memset(regs, 0, sizeof(regs));
	regs[2][VB_VERSION / 4] = 0x50010000;
	memset(&session, 0, sizeof(session));
	notifications = confirms = reject_at = 0;
	coherent = valid = true;
	extra = more;
	assert(venus_boot_prepare(&boot, (uint8_t *)ram, &token));
	assert(venus_boot_start(&boot, &token) && boot.done && notifications == 1);
	assert(!ram[98] && !ram[112] && boot.next[1] == (more ? 9u : 7u));
}
static int adopt(void)
{
	return venus_session_adopt(&session, &boot, &token, &pas, &cfg, shared, &kick);
}
static void refuse(void)
{
	uint32_t before[VB_DATA + 8];
	memcpy(before, ram, sizeof(before));
	struct venus_session saved = session;
	assert(adopt() < 0 && !boot.next[0] && notifications == 1);
	assert(!memcmp(before, ram, sizeof(before)) && !memcmp(&saved, &session, sizeof(saved)));
}
#define REJECT(field, bad) do { __typeof__(field) orig = field; field = bad; refuse(); field = orig; } while (0)
int main(void)
{
	ram = (uint32_t *)(((uintptr_t)arena + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1));
	cmd = ram + VB_DATA;
	msg = cmd + VB_WORDS;
	dbg = msg + VB_WORDS;
	start(true);
	REJECT(valid, false); REJECT(coherent, false); REJECT(leaving, true);
	REJECT(boot.generation, 1); REJECT(boot.owner, NULL);
	REJECT(venus_pas_owner, NULL); REJECT(pas.state, 1); REJECT(pas.operation, 0);
	REJECT(pas.answer, 1); REJECT(pas.status, 1);
	REJECT(boot.prepared, false); REJECT(boot.done, false); REJECT(boot.sent, false);
	REJECT(boot.ic, 0); REJECT(boot.wrapper, 0); REJECT(boot.cs, 0);
	REJECT(boot.status, 3); REJECT(boot.irq, VB_WATCHDOG); REJECT(boot.error, 1);
	REJECT(boot.ack_bytes, 24); REJECT(boot.encoder_mask, 1); REJECT(boot.encoder_mask, 2);
	REJECT(boot.hfi.iova, VENUS_IOVA_FIRST + 4096); REJECT(boot.hfi.base, ram + 1);
	REJECT(boot.next[1], 8); REJECT(boot.next[2], VB_WORDS); REJECT(boot.messages, 1);
	REJECT(boot.debug, 2); REJECT(cfg.session, 0); REJECT(cfg.inputs, 1);
	REJECT(session.state, VENUS_OPEN); REJECT(session.hfi.base, ram);
	REJECT(ram[1], 0); REJECT(ram[84], 0); REJECT(ram[85], 4); REJECT(cmd[1], 0);
	REJECT(ram[98], 1); REJECT(ram[112], 1); REJECT(ram[99], 8);
	REJECT(ram[113], VB_WORDS); REJECT(ram[87], 0); REJECT(ram[103], 1);
	REJECT(msg[0], UINT32_MAX); REJECT(msg[1], VENUS_HFI_EVENT); REJECT(msg[2], 1);
	REJECT(msg[6], 1); REJECT(msg[8], VENUS_HFI_SYS_INIT_DONE);
	REJECT(dbg[1], VENUS_HFI_SYS_IDLE); REJECT(dbg[0], VENUS_HFI_RX_BYTES + 4);
	REJECT(reject_at, confirms + 2);
	assert(venus_session_adopt(&session, &boot, &token, &pas, &cfg, NULL, &kick) < 0);
	assert(venus_session_adopt(&session, &boot, &token, &pas, &cfg, shared, ram + 85) < 0);
	assert(venus_session_adopt((void *)ram, &boot, &token, &pas, &cfg, shared, &kick) < 0);
	assert(venus_session_adopt((void *)boot.rx, &boot, &token, &pas, &cfg, shared, &kick) < 0);
	assert(venus_session_adopt(&session, &boot, &token, &pas, &cfg, shared,
	    (void *)((uintptr_t)&kick + 1)) < 0);
	assert(ram[85] == 3 && !ram[98] && !ram[112]);

	/* A second ACK within the claimed prefix cannot be hidden by counts. */
	memcpy(msg + 7, ack, sizeof(ack));
	ram[99] = boot.next[1] = 14;
	refuse();
	assert(venus_boot_restore(&boot, true));

	/* A duplicate after the verified prefix is left pending. It must
	 * stop the normal MSG client before any OPEN can be published. */
	start(false);
	memcpy(msg + 7, ack, sizeof(ack));
	ram[99] = 14;
	assert(!adopt() && ram[98] == 7 && !kick);
	struct venus_hfi_reply unexpected;
	assert(venus_session_step(&session, boot.rx, sizeof(boot.rx), &unexpected, &kick) ==
	    VENUS_HFI_CORRUPT);
	assert(session.state == VENUS_FAILED && ram[85] == 3 && notifications == 1);
	assert(venus_boot_restore(&boot, true));

	for (unsigned i = 0; i < 4; i++) {
		start(i != 0);
		ram[95] = i & 1; ram[109] = (i >> 1) & 1;
		/* Preserve arrivals between boot and handoff, even just after
		 * the ACK. The session consumes them before sending OPEN. */
		if (i) {
			msg[9] = 8; msg[10] = VENUS_HFI_SYS_IDLE; ram[99] = 11;
			memcpy(dbg + 7, text, sizeof(text)); ram[113] = 14;
		}
		assert(!adopt() && kick == !!i && boot.next[0] == 3 && notifications == 1);
		assert(session.state == VENUS_OPEN && !session.expected && session.next_tag == 1);
		assert(session.hfi.base == ram && session.config.session == cfg.session);
		assert(ram[84] == 3 && ram[85] == 3 && ram[98] == (i ? 9u : 7u) && ram[112] == (i ? 7u : 0u));
		assert(ram[94] == !i && !ram[108]);
		assert(venus_session_adopt(&other, &boot, &token, &pas, &cfg, shared, &kick) < 0);
		struct venus_hfi_reply reply;
		if (i) {
			assert(!venus_hfi_receive(&session.hfi, VENUS_HFI_DBG, boot.rx, sizeof(boot.rx), &kick));
			assert(boot.rx[1] == VENUS_HFI_SYS_DEBUG && ram[112] == 14);
			assert(!venus_session_step(&session, boot.rx, sizeof(boot.rx), &reply, &kick));
			assert(reply.type == VENUS_HFI_SYS_IDLE && ram[98] == 11 && ram[85] == 3);
		}
		assert(!venus_session_step(&session, boot.rx, sizeof(boot.rx), &reply, &kick));
		assert(kick && !reply.type && session.expected == VENUS_HFI_OPEN_DONE);
		assert(ram[85] == 8 && cmd[1] == 0x10001 && cmd[3] == 20 && cmd[4] == 0x10007 &&
		    cmd[5] == cfg.session && cmd[6] == 1 && cmd[7] == VENUS_HFI_H264);
		ram[84] = 8;
		memcpy(msg + ram[99], (uint32_t[]){24, VENUS_HFI_OPEN_DONE, cfg.session, 0, 0, 0}, 24);
		ram[99] += 6;
		assert(!venus_session_step(&session, boot.rx, sizeof(boot.rx), &reply, &kick));
		assert(session.state == VENUS_SETUP && !session.expected && ram[85] == 8);
		assert(venus_boot_restore(&boot, true));
	}
	puts("Boot to AVC: one SYS_INIT, live queue cursors, late arrivals and rejection paths passed");
	return 0;
}
