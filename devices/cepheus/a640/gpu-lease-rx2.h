/* SPDX-License-Identifier: MIT */
#include "gpu-lease.h"
#ifndef A640_GPU_LEASE_SECONDS
#define A640_GPU_LEASE_SECONDS 120
#endif
#if A640_GPU_LEASE_SECONDS < 120 || A640_GPU_LEASE_SECONDS > 300
#error "Native GPU diagnostic lease must be bounded to 120..300 seconds"
#endif
static struct a640_gpu_lease gpu_lease;
static struct cepheus_rsc_trace *gpu_lease_trace;
static uint32_t gpu_lease_cx, gpu_lease_mx;
static uint64_t gpu_lease_deadline;
static bool gpu_lease_poisoned;

static bool
gpu_lease_carveout(void)
{
    static uint8_t map[65536] __attribute__((aligned(8)));
    uint64_t size = sizeof(map), key, stride;
    uint32_t version;
    if (EFI_ERROR(BS->get_memory_map(&size, map, &key, &stride, &version)) ||
        stride < sizeof(efi_memory_descriptor) || stride % 8 || size > sizeof(map) || size % stride)
        return false;
    bool covered = false;
    const uint64_t base = 0x0000000098f15000ULL, end = base + 0x2000;
    for (uint64_t at = 0; at < size; at += stride) {
        const efi_memory_descriptor *d = (const void *)(map + at);
        if (d->pages > (UINT64_MAX - d->phys_start) / 4096)
            return false;
        const uint64_t stop = d->phys_start + 4096 * d->pages;
        if (stop <= base || d->phys_start >= end)
            continue;
        if (d->type != 0)
            return false;
        covered |= d->phys_start <= base && stop >= end;
    }
    return covered;
}

static bool
gpu_native_requested(const char *line)
{
    for (const char *c = line; *c; ++c)
        if ((c == line || c[-1] == ' ') && starts_with(c, "adreno_native="))
            return true;
    return false;
}

static bool
gpu_lease_publish(char *line, unsigned *length, unsigned capacity, const char *args, uint64_t budget)
{
    struct cepheus_rsc_trace *trace = rsc_trace_table();
    if (!arc_fixture_ready() || !trace || trace->lease_abi != CEPHEUS_RSC_LEASE_ABI ||
        trace->lease || gpu_lease_trace || !gpu_lease_carveout() ||
        capacity - *length < 64)
        return false;
    memset(&gpu_lease, 0, sizeof(gpu_lease));
    gpu_lease.magic = A640_GPU_LEASE_MAGIC;
    gpu_lease.version = A640_GPU_LEASE_VERSION;
    gpu_lease.bytes = sizeof(gpu_lease);
    gpu_lease.reserved = 1; /* Exact ZAP carveout covered by EfiReservedMemoryType. */
    gpu_lease.generation = READ_SYSREG(CNTVCT_EL0) | 1;
    static const char renew[] = "gpu_lease_renew=1";
    for (const char *c = args; budget == 0 && *c; ++c) {
        if ((c == args || c[-1] == ' ') && starts_with(c, renew) &&
            (c[sizeof(renew) - 1] == ' ' || c[sizeof(renew) - 1] == '\0')) {
            gpu_lease.features = A640_LEASE_RENEWABLE;
            break;
        }
    }
    gpu_lease_trace = trace;
    char text[64];
    format_into(text, sizeof(text), "gpu_lease_pa=0x%x gpu_lease_secs=%d ", (uint64_t)(uintptr_t)&gpu_lease, (uint64_t)A640_GPU_LEASE_SECONDS);
    for (const char *c = text; *c; ++c)
        line[(*length)++] = *c;
    clean_dcache((uintptr_t)&gpu_lease, (uintptr_t)&gpu_lease + sizeof(gpu_lease));
    return true;
}

static void
gpu_lease_poll(void)
{
    if (!gpu_lease_trace)
        return;
    if (gpu_lease_deadline && READ_SYSREG(CNTVCT_EL0) >= gpu_lease_deadline)
        ST->rt->reset_system(0, 0, 0, NULL);
    const uintptr_t shared = (uintptr_t)&gpu_lease;
    flush_dcache(shared + 128, shared + 256);
    const uint32_t request = gpu_lease.request;
    if (request > gpu_lease.reply) {
        __asm__ volatile("dsb sy" ::: "memory");
        struct arc_result cx = { 0 }, mx = { 0 };
        uint32_t result = 1;
        const uint32_t op = gpu_lease.operation;
        const bool renew = op == A640_LEASE_RENEW;
        const bool renewal_allowed = renew && (gpu_lease.features & A640_LEASE_RENEWABLE) &&
            running_live && !((const volatile struct kernel_live *)running_live)->stop && gpu_lease_deadline &&
            !gpu_lease_trace->lease_blocked;
        if (!gpu_lease_poisoned && !arc_broken && !gpu_lease_trace->triggers &&
            gpu_lease_trace->send_calls == gpu_lease_trace->preflight_calls &&
            gpu_lease_trace->lease_abi == CEPHEUS_RSC_LEASE_ABI &&
            gpu_lease.request_generation == gpu_lease.generation &&
            request == gpu_lease.reply + 1 && op >= A640_LEASE_ACQUIRE &&
            (op <= A640_LEASE_RELEASE || renewal_allowed) &&
            ((op == A640_LEASE_ACQUIRE) ? !gpu_lease_trace->lease : gpu_lease_trace->lease)) {
            gpu_lease_trace->lease = 1;
            arc_read_one(ARC_CX, &cx);
            if (cx.outcome == ARC_READ_OK)
                arc_read_one(ARC_MX, &mx);
            if (cx.outcome == ARC_READ_OK && mx.outcome == ARC_READ_OK &&
                cx.response >= 2 && cx.response <= 7 && mx.response >= 2 && mx.response <= 7 &&
                (op == A640_LEASE_ACQUIRE || (cx.response == gpu_lease_cx && mx.response == gpu_lease_mx)) &&
                (!renew || READ_SYSREG(CNTVCT_EL0) < gpu_lease_deadline)) {
                result = 0;
                gpu_lease_cx = cx.response;
                gpu_lease_mx = mx.response;
                if (op == A640_LEASE_RELEASE) {
                    gpu_lease_trace->lease = 0;
                    gpu_lease_deadline = 0;
                } else if (op == A640_LEASE_ACQUIRE || renew) {
                    gpu_lease_deadline = READ_SYSREG(CNTVCT_EL0) + (uint64_t)A640_GPU_LEASE_SECONDS * READ_SYSREG(CNTFRQ_EL0);
                }
            } else {
                /* An ambiguous operation retains the gate until reset. */
                gpu_lease_poisoned = true;
                uint64_t abort_at = READ_SYSREG(CNTVCT_EL0) + 15 * READ_SYSREG(CNTFRQ_EL0);
                if (!gpu_lease_deadline || abort_at < gpu_lease_deadline)
                    gpu_lease_deadline = abort_at;
            }
        }
        gpu_lease.result = result;
        gpu_lease.held = gpu_lease_trace->lease;
        gpu_lease.blocked = gpu_lease_trace->lease_blocked;
        gpu_lease.cx = cx.response;
        gpu_lease.mx = mx.response;
        gpu_lease.outcome_cx = cx.outcome;
        gpu_lease.outcome_mx = mx.outcome;
        gpu_lease.reply_generation = gpu_lease.generation;
        __asm__ volatile("dsb sy" ::: "memory");
        gpu_lease.reply = request;
        clean_dcache(shared + 256, shared + sizeof(gpu_lease));
    }
    if (gpu_lease_deadline && READ_SYSREG(CNTVCT_EL0) >= gpu_lease_deadline)
        ST->rt->reset_system(0, 0, 0, NULL);
}
