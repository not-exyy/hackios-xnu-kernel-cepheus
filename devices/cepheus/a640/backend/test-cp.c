/* SPDX-License-Identifier: APSL-2.0 */
#include "backend.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { SIZE = 8192, START = 8190, END = 7, BASE = 0x800, CNTL = 0x802,
    RPTR = 0x806, WPTR = 0x807, FAULT = 0x821, STATUS = 0x210, IRQ = 0x201,
    FENCE = 0x80 / 4, PUBLIC_FENCE = 0x40 / 4 };
enum scenario { NORMAL, LATE_OLD, CPU_RECOVERY, ONLY_FETCHED, NO_FETCH, WRONG_MARKER,
    FAULT_AFTER, IOMMU_AFTER, RESET_AFTER, HUNG, WRONG_BASE, BAD_SIZE, BUSY_BEFORE,
    FAULT_BEFORE, FAIL_CLEAN, STALE_SCRATCH, LOST_LEASE, BUSY_AFTER, STALE_WPTR, RESET_DURING_SAMPLE };
struct cp {
    _Alignas(64) uint32_t cpu_ring[SIZE], cpu_scratch[1024];
    uint32_t dev_ring[SIZE], dev_scratch[1024], gpu[FAULT + 1], timeline;
    enum scenario mode;
    unsigned lease_count, cleans, delays;
    uint64_t epoch;
    uint32_t fsr;
};
static bool lease(void *ctx, uint64_t *epoch, uint32_t *fsr)
{
    struct cp *cp = ctx;
    cp->lease_count++;
    if (cp->mode == RESET_DURING_SAMPLE && cp->gpu[RPTR] == END && !(cp->lease_count & 1)) cp->epoch++;
    *epoch = cp->epoch;
    *fsr = cp->fsr;
    return cp->mode != LOST_LEASE || cp->lease_count < 2;
}
static bool clean(void *ctx, enum a640_dma_object obj, size_t offset, size_t bytes)
{
    struct cp *cp = ctx;
    assert(!(offset & 3) && !(bytes & 3));
    if (obj == A640_SCRATCH) {
        assert((offset == 0 || offset == FENCE * 4) && bytes == 4);
        if (cp->mode != STALE_SCRATCH) cp->dev_scratch[offset/4] = cp->cpu_scratch[offset/4];
        return true;
    }
    assert((offset == START*4 && bytes == 8) || (!offset && bytes == 28));
    cp->cleans++;
    if (cp->mode == FAIL_CLEAN && !offset) return false;
    memcpy(cp->dev_ring + offset/4, cp->cpu_ring + offset/4, bytes);
    return true;
}
static bool invalidate(void *ctx, size_t offset, size_t bytes)
{
    struct cp *cp = ctx;
    assert((offset == 0 || offset == FENCE*4) && bytes == 4);
    cp->cpu_scratch[offset/4] = cp->dev_scratch[offset/4];
    return true;
}
static uint32_t command(unsigned op, unsigned words)
{
    return 7u << 28 | (1u ^ (unsigned)__builtin_parity(op)) << 23 | op << 16 |
        (1u ^ (unsigned)__builtin_parity(words)) << 15 | words;
}
static void step(void *ctx, unsigned us)
{
    struct cp *cp = ctx;
    assert(us == 100);
    if (cp->delays++) return;
    assert(cp->gpu[WPTR] == END && cp->cleans == 2);
    uint32_t *ring = cp->dev_ring;
    assert(ring[START] == command(0x3d, 3) && ring[START+1] == 0x01200000 && !ring[0]);
    assert(ring[1] == 0x600dc0de && ring[2] == command(0x46, 4) && ring[3] == 4);
    assert(ring[4] == 0x01200080 && !ring[5] && ring[6] == 42);
    if (cp->mode != NO_FETCH) cp->gpu[RPTR] = END;
    if (cp->mode == ONLY_FETCHED) return;
    cp->dev_scratch[0] = cp->mode == WRONG_MARKER ? 0xdead : ring[1];
    if (cp->mode == CPU_RECOVERY) {
        cp->dev_scratch[PUBLIC_FENCE] = ring[6];
        return;
    }
    cp->dev_scratch[FENCE] = cp->mode == LATE_OLD ? 41 : ring[6];
    switch (cp->mode) {
    case FAULT_AFTER: cp->gpu[FAULT] = 1; break;
    case IOMMU_AFTER: cp->fsr = 0x10; break;
    case RESET_AFTER: cp->epoch++; break;
    case HUNG: cp->gpu[IRQ] = 1u << 23; break;
    case BUSY_AFTER: cp->gpu[STATUS] = 2; break;
    case STALE_WPTR: cp->gpu[WPTR] = START; break;
    default: break;
    }
}
static struct a640_cp_mapping setup(struct cp *cp, enum scenario mode)
{
    memset(cp, 0, sizeof(*cp));
    cp->mode = mode;
    cp->epoch = 7;
    cp->timeline = 41;
    cp->gpu[BASE] = mode == WRONG_BASE ? 0x02000000 : 0x01000000;
    cp->gpu[CNTL] = mode == BAD_SIZE ? 0x0800020b : 0x0800020c;
    cp->gpu[STATUS] = mode == BUSY_BEFORE ? 2 : 1;
    cp->gpu[FAULT] = mode == FAULT_BEFORE;
    cp->gpu[RPTR] = cp->gpu[WPTR] = START;
    cp->dev_scratch[FENCE] = 41;
    return (struct a640_cp_mapping){cp, cp->gpu, cp->cpu_ring, cp->cpu_scratch,
        sizeof(cp->gpu), sizeof(cp->cpu_ring), sizeof(cp->cpu_scratch), &cp->timeline,
        lease, clean, invalidate, step};
}
int main(void)
{
    const struct a640_board *board = a640_choose_board("cepheus", 7, 0x153, 0x20002, 0x06040001);
    static struct cp cp;
    struct a640_smoke_result r;
    for (enum scenario mode = NORMAL; mode <= RESET_DURING_SAMPLE; mode++) {
        struct a640_cp_mapping m = setup(&cp, mode);
        enum a640_attempt attempt = A640_NEW;
        assert(a640_smoke_mapped(board, &attempt, &m, &r) == (mode == NORMAL));
        if (mode == NORMAL) {
            assert(attempt == A640_VERIFIED && r.submitted && r.polls == 2);
            assert(r.marker == 0x600dc0de && r.expected_fence == 42 && r.fence == 42);
            assert(r.before.rptr == START && r.after.rptr == END && r.target_wptr == END);
            assert(r.before.generation == r.after.generation && r.after.rbbm_status == 1);
        }
        if (mode == STALE_SCRATCH || mode == FAIL_CLEAN || mode == LOST_LEASE)
            assert(!r.submitted && cp.gpu[WPTR] == START);
        if (mode == ONLY_FETCHED || mode == NO_FETCH || mode == CPU_RECOVERY ||
            mode == WRONG_MARKER || mode == BUSY_AFTER) assert(r.polls == 20000);
        if (mode == CPU_RECOVERY) assert(r.fence == 0 && cp.dev_scratch[PUBLIC_FENCE] == 42);
        if (mode == RESET_AFTER || mode == RESET_DURING_SAMPLE) assert(r.fence == 42 && r.after.generation == 8);
        if (mode == IOMMU_AFTER) assert(r.after.context_fsr == 0x10);
        if (mode == FAULT_AFTER) assert(r.after.cp_fault == 1);
        if (mode == LATE_OLD) assert(r.fence == 41 && r.expected_fence == 42);
        if (attempt != A640_NEW) {
            unsigned checks = cp.lease_count;
            assert(!a640_smoke_mapped(board, &attempt, &m, &r) && cp.lease_count == checks);
        }
    }
    struct a640_cp_mapping m = setup(&cp, NORMAL);
    enum a640_attempt attempt = A640_NEW;
    cp.timeline = UINT32_MAX;
    assert(!a640_smoke_mapped(board, &attempt, &m, &r) && !cp.lease_count);
    cp.timeline = 41;
    m.scratch = m.ring;
    assert(!a640_smoke_mapped(board, &attempt, &m, &r) && !cp.lease_count);
    puts("PASS CP smoke 24B156 host model: separate CPU/device memory, private fence, hardware ring drain, reset and fault checks; 20 outcomes including controls");
    return 0;
}
