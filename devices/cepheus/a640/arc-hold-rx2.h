/* SPDX-License-Identifier: MIT */
/* A bounded lease on the existing ACTIVE floors. This never issues an ARC write. */
enum arc_lease_op { ARC_LEASE_ACQUIRE = 1, ARC_LEASE_CHECK, ARC_LEASE_RELEASE };
enum arc_lease_result { ARC_LEASE_OK, ARC_LEASE_SAMPLE_FAILED, ARC_LEASE_FLOOR_CHANGED };
enum { ARC_GPU_CX = 2, ARC_GPU_MX = 2, ARC_LAST_INDEX = 7 };

struct arc_lease_report {
    uint32_t magic, size, op, result, gate, gpu_cx, gpu_mx, blocked;
    uint64_t elapsed_ms;
    struct arc_report arc;
};

static struct cepheus_rsc_trace *arc_lease_owner;
static uint64_t arc_lease_start, arc_lease_deadline;
static uint32_t arc_lease_cx, arc_lease_mx;

static void
arc_lease_drop(void)
{
    if (arc_lease_owner)
        arc_lease_owner->lease = 0;
    arc_lease_owner = NULL;
}

static void
arc_lease_expire(uint64_t now)
{
    if (arc_lease_owner && !arc_broken && now >= arc_lease_deadline)
        arc_lease_drop();
}

static bool
arc_lease_permits(const char *cmd)
{
    return !arc_lease_owner || starts_with(cmd, "getvar:") || str_eq(cmd, "upload") ||
        starts_with(cmd, "oem darwin-read ") || str_eq(cmd, "oem arc-held") ||
        str_eq(cmd, "oem arc-release") || str_eq(cmd, "oem log") ||
        str_eq(cmd, "oem screenshot") || str_eq(cmd, "reboot");
}

static void
arc_lease_command(enum arc_lease_op op)
{
    static struct arc_lease_report report;
    staged_data = NULL;
    staged_len = 0;
    struct cepheus_rsc_trace *trace = rsc_trace_table();
    const bool acquiring = op == ARC_LEASE_ACQUIRE;
    if (!arc_fixture_ready() || !trace || trace->lease_abi != CEPHEUS_RSC_LEASE_ABI ||
        !str_eq(last_result, "idle") || (acquiring ? trace->lease || arc_lease_owner :
            trace != arc_lease_owner || !trace->lease)) {
        fb_reply("FAIL", "GPU floor lease unavailable in this RX2 state");
        return;
    }
    if (acquiring)
        trace->lease = 1;
    if (op == ARC_LEASE_RELEASE)
        arc_lease_drop();

    memset(&report, 0, sizeof(report));
    report.magic = 0x48435241;
    report.size = sizeof(report);
    report.op = op;
    report.arc.magic = 0x52435241;
    report.arc.size = sizeof(report.arc);
    arc_read_one(ARC_CX, &report.arc.cx);
    if (report.arc.cx.outcome == ARC_READ_OK)
        arc_read_one(ARC_MX, &report.arc.mx);

    const uint64_t now = READ_SYSREG(CNTVCT_EL0), freq = READ_SYSREG(CNTFRQ_EL0);
    const uint32_t cx = report.arc.cx.response, mx = report.arc.mx.response;
    if (report.arc.cx.outcome != ARC_READ_OK || report.arc.mx.outcome != ARC_READ_OK) {
        report.result = ARC_LEASE_SAMPLE_FAILED;
    } else if (cx < ARC_GPU_CX || mx < ARC_GPU_MX || cx > ARC_LAST_INDEX || mx > ARC_LAST_INDEX ||
        (!acquiring && (cx != arc_lease_cx || mx != arc_lease_mx))) {
        report.result = ARC_LEASE_FLOOR_CHANGED;
    } else if (acquiring) {
        /* max(inherited, GPU) equals the verified inherited pair. */
        arc_lease_owner = trace;
        arc_lease_start = now;
        arc_lease_deadline = now + 60 * freq;
        arc_lease_cx = cx;
        arc_lease_mx = mx;
    }
    if (arc_broken) {
        trace->lease = 1;       /* Keep legacy transmitters out until reset. */
        arc_reset_deadline = now + 15 * freq;
    } else if (report.result != ARC_LEASE_OK) {
        trace->lease = 0;
        arc_lease_drop();
    }

    report.gate = trace->lease;
    report.blocked = trace->lease_blocked;
    if (arc_lease_owner) {
        report.gpu_cx = ARC_GPU_CX;
        report.gpu_mx = ARC_GPU_MX;
    }
    if (!acquiring)
        report.elapsed_ms = (now - arc_lease_start) * 1000 / freq;
    staged_data = (const char *)&report;
    staged_len = sizeof(report);
    fb_reply("OKAY", "staged ARC floor lease evidence");
}
