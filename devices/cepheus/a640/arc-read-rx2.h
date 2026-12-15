/* SPDX-License-Identifier: MIT */
#include <stdbool.h>

/* Isolated cepheus diagnostic. TCS1 is the second ACTIVE slot set in DRV2. */
enum {
    ARC_TCS0 = 0x18220d00, ARC_TCS1 = ARC_TCS0 + 672,
    ARC_IRQ_ENABLE = 0x0, ARC_IRQ_STATUS = 0x4, ARC_IRQ_CLEAR = 0x8,
    ARC_WAIT = 0x10, ARC_CONTROL = 0x14, ARC_STATUS = 0x18, ARC_CMD_ENABLE = 0x1c,
    ARC_MSGID = 0x30, ARC_ADDR = 0x34, ARC_DATA = 0x38, ARC_CMD_STATUS = 0x3c, ARC_RESPONSE = 0x40,
    ARC_ENABLE = 1 << 16, ARC_TRIGGER = 1 << 24, ARC_TCS1_IRQ = 1 << 1,
    ARC_READ_RESP = 0x108, ARC_ISSUED = 1 << 8, ARC_COMPLETE = 1 << 16,
    ARC_CX = 0x30000, ARC_MX = 0x30010,
};

enum arc_outcome { ARC_UNREAD, ARC_REFUSED, ARC_PROGRAM, ARC_TIMEOUT, ARC_CLEANUP, ARC_READ_OK };
struct arc_result {
    uint32_t outcome, addr, before_irq, before_cmd, before_control, before_wait;
    uint32_t status, cmd_status, irq, response, end_irq, end_control, end_enable, end_wait;
};
struct arc_report { uint32_t magic, size; struct arc_result cx, mx; };
static bool arc_broken;
static uint64_t arc_reset_deadline;

static uint32_t
arc_mmio(uintptr_t addr)
{
    return *(volatile const uint32_t *)addr;
}

static void
arc_mmio_write(uintptr_t addr, uint32_t value)
{
    *(volatile uint32_t *)addr = value;
    __asm__ volatile ("dsb sy" ::: "memory");
}

static void
arc_read_one(uint32_t addr, struct arc_result *r)
{
    const uintptr_t tcs = ARC_TCS1;
    r->addr = addr;
    r->before_irq = arc_mmio(ARC_TCS0 + ARC_IRQ_STATUS);
    r->before_cmd = arc_mmio(tcs + ARC_CMD_STATUS);
    r->before_control = arc_mmio(tcs + ARC_CONTROL);
    r->before_wait = arc_mmio(tcs + ARC_WAIT);
    if (arc_mmio(ARC_TCS0 + ARC_STATUS) != 1 || arc_mmio(ARC_TCS0 + ARC_CMD_ENABLE) ||
        arc_mmio(tcs + ARC_STATUS) != 1 || arc_mmio(tcs + ARC_CMD_ENABLE) || r->before_control ||
        (r->before_irq & ARC_TCS1_IRQ) || !(arc_mmio(ARC_TCS0 + ARC_IRQ_ENABLE) & ARC_TCS1_IRQ)) {
        r->outcome = ARC_REFUSED;
        return;
    }

    const uint32_t msgid = arc_mmio(tcs + ARC_MSGID), previous_addr = arc_mmio(tcs + ARC_ADDR);
    arc_broken = true;
    arc_mmio_write(tcs + ARC_MSGID, ARC_READ_RESP);
    arc_mmio_write(tcs + ARC_ADDR, addr);
    arc_mmio_write(tcs + ARC_WAIT, 1);
    arc_mmio_write(tcs + ARC_CMD_ENABLE, 1);
    if (arc_mmio(tcs + ARC_MSGID) != ARC_READ_RESP || arc_mmio(tcs + ARC_ADDR) != addr ||
        arc_mmio(tcs + ARC_WAIT) != 1 || arc_mmio(tcs + ARC_CMD_ENABLE) != 1) {
        r->outcome = ARC_PROGRAM;
        return;
    }
    arc_mmio_write(tcs + ARC_CONTROL, ARC_ENABLE);
    if (arc_mmio(tcs + ARC_CONTROL) != ARC_ENABLE) {
        r->outcome = ARC_PROGRAM;
        return;
    }
    arc_mmio_write(tcs + ARC_CONTROL, ARC_ENABLE | ARC_TRIGGER);

    const uint64_t until = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0);
    do {
        r->irq = arc_mmio(ARC_TCS0 + ARC_IRQ_STATUS);
        r->status = arc_mmio(tcs + ARC_STATUS);
        r->cmd_status = arc_mmio(tcs + ARC_CMD_STATUS);
        if ((r->irq & ARC_TCS1_IRQ) && r->status == 1 &&
            (r->cmd_status & (ARC_ISSUED | ARC_COMPLETE)) == (ARC_ISSUED | ARC_COMPLETE))
            break;
        if (READ_SYSREG(CNTVCT_EL0) >= until) {
            r->outcome = ARC_TIMEOUT;
            return;
        }
        __asm__ volatile ("yield");
    } while (true);
    r->response = arc_mmio(tcs + ARC_RESPONSE);

    arc_mmio_write(tcs + ARC_CONTROL, ARC_ENABLE);
    if (arc_mmio(tcs + ARC_CONTROL) != ARC_ENABLE) {
        r->outcome = ARC_CLEANUP;
        return;
    }
    arc_mmio_write(tcs + ARC_CONTROL, 0);
    if (arc_mmio(tcs + ARC_CONTROL)) {
        r->outcome = ARC_CLEANUP;
        return;
    }
    arc_mmio_write(tcs + ARC_CMD_ENABLE, 0);
    arc_mmio_write(tcs + ARC_WAIT, r->before_wait);
    arc_mmio_write(tcs + ARC_MSGID, msgid);
    arc_mmio_write(tcs + ARC_ADDR, previous_addr);
    arc_mmio_write(ARC_TCS0 + ARC_IRQ_CLEAR, ARC_TCS1_IRQ);
    r->end_irq = arc_mmio(ARC_TCS0 + ARC_IRQ_STATUS);
    r->end_control = arc_mmio(tcs + ARC_CONTROL);
    r->end_enable = arc_mmio(tcs + ARC_CMD_ENABLE);
    r->end_wait = arc_mmio(tcs + ARC_WAIT);
    if ((r->end_irq & ARC_TCS1_IRQ) || r->end_control || r->end_enable || r->end_wait != r->before_wait ||
        arc_mmio(tcs + ARC_MSGID) != msgid || arc_mmio(tcs + ARC_ADDR) != previous_addr) {
        r->outcome = ARC_CLEANUP;
        return;
    }
    arc_broken = false;
    r->outcome = ARC_READ_OK;
}

static bool
arc_fixture_ready(void)
{
    const struct cepheus_rsc_trace *trace = rsc_trace_table();
    return !arc_broken && trace && trace->probes == 1 && !trace->triggers &&
        trace->send_calls == trace->preflight_calls && arc_mmio(0x18220000) == 0x00010700 &&
        arc_mmio(0x1822000c) == 0x800c8104;
}

static void
arc_reset_test(void)
{
    if (!arc_fixture_ready()) {
        fb_reply("FAIL", "DRV2 fixture unavailable");
        return;
    }
    arc_broken = true;
    arc_reset_deadline = READ_SYSREG(CNTVCT_EL0) + 4 * READ_SYSREG(CNTFRQ_EL0);
    fb_reply("OKAY", "scheduled PSCI reset in four seconds");
}

static void
arc_poll_reset(uint64_t now)
{
    if (arc_reset_deadline && now >= arc_reset_deadline)
        ST->rt->reset_system(0 /* EfiResetCold */, 0, 0, NULL);
}

static void
arc_export(void)
{
    static struct arc_report report;
    staged_data = NULL;
    staged_len = 0;
    if (!arc_fixture_ready()) {
        fb_reply("FAIL", "requires idle verified DRV2; reboot after ambiguity");
        return;
    }
    memset(&report, 0, sizeof(report));
    report.magic = 0x52435241;
    report.size = sizeof(report);
    arc_read_one(ARC_CX, &report.cx);
    if (report.cx.outcome == ARC_READ_OK)
        arc_read_one(ARC_MX, &report.mx);
    if (arc_broken)
        arc_reset_deadline = READ_SYSREG(CNTVCT_EL0) + 15 * READ_SYSREG(CNTFRQ_EL0);
    staged_data = (const char *)&report;
    staged_len = sizeof(report);
    fb_reply("OKAY", "staged ARC read evidence");
}
