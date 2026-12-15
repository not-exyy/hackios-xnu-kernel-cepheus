/* SPDX-License-Identifier: APSL-2.0
 * Derived from HakiOS drivers/gpu/hakios.adreno.c (d4566a48), steps 14, 21
 * and the normal timestamp submission. Isolated implementation, 2026-12-08.
 */
#include "backend.h"
#include "perf.h"
#include "../hfi-plan.h"
#ifdef KERNEL
#include <libkern/crypto/sha2.h>
#include <libkern/libkern.h>
#else
#include <CommonCrypto/CommonDigest.h>
#include <string.h>
#endif
#include "profile.inc"
#include "../../../../drivers/board/adreno640_vayu_hfi.h"

const struct a640_board *
a640_choose_board(const char *device_type, size_t length, uint32_t soc,
    uint32_t revision, uint32_t chip)
{
    if (!device_type || (length != 7 && length != 8) || memcmp(device_type, "cepheus", 7) ||
        (length == 8 && device_type[7]) || soc != 0x153 || revision >> 16 != 2 ||
        chip != cepheus.chip_id) {
        return NULL;
    }
    return &cepheus;
}

#define QUEUE_OFFSET A640_HFI_QUEUE_OFFSET
#define QUEUE_BYTES A640_HFI_QUEUE_BYTES

bool
a640_prepare_hfi_page(const struct a640_board *board, void *memory, size_t bytes)
{
    return board == &cepheus && a640_vayu_hfi_page(memory, bytes);
}

/* Exact block runs from V12.5.1.0.RFAMIXM's 37,680-byte GMU image. Validate
 * the whole image and all headers before the first write to an owned mapping. */
static const struct segment {
    enum a640_region region;
    uint32_t address, bytes, region_offset;
} segments[] = {
    { A640_ITCM,   0x00000, 0x0030, 0 },
    { A640_ITCM,   0x00200, 0x0140, 0x200 },
    { A640_ITCM,   0x00400, 0x38bc, 0x400 },
    { A640_ICACHE, 0x04000, 0x3a58, 0 },
    { A640_DTCM,   0x40000, 0x1b20, 0 },
    { A640_DTCM,   0x43fe0, 0x0014, 0x3fe0 },
    { A640_DCACHE, 0x57000, 0x0308, 0x13000 },
};
#define SEGMENTS (sizeof(segments) / sizeof(segments[0]))

static uint32_t
le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
stock_image(const uint8_t *fw, size_t size)
{
    static const uint8_t expected[32] = {
        0x3f,0xf0,0xc0,0x27,0x08,0xbb,0xe7,0x86,0x41,0xdb,0x88,0x7f,0xa6,0x2f,0x3a,0x7f,
        0x93,0x37,0x93,0x4d,0x0c,0x2c,0xe0,0xb9,0x61,0xef,0x7c,0x43,0x17,0x25,0x91,0xd2,
    };
    uint8_t digest[32];
    if (!fw || size != 37680) return false;
#ifdef KERNEL
    SHA256_CTX hash;
    SHA256_Init(&hash);
    SHA256_Update(&hash, fw, size);
    SHA256_Final(digest, &hash);
#else
    CC_SHA256(fw, (CC_LONG)size, digest);
#endif
    if (memcmp(digest, expected, sizeof(expected))) return false;
    size_t at = 0;
    for (size_t i = 0; i < SEGMENTS; i++) {
        const struct segment *s = &segments[i];
        if (size - at < 16 || le32(fw + at) != s->address || le32(fw + at + 4) != s->bytes ||
            size - at - 16 < s->bytes) return false;
        at += 16 + s->bytes;
    }
    return at == size;
}

bool
a640_load_stock_gmu(const struct a640_board *board, enum a640_attempt *attempt,
    const struct a640_load_owner *owner, const uint8_t *fw, size_t size)
{
    if (board != &cepheus || !attempt || *attempt != A640_NEW || !owner ||
        !owner->reset_held || !owner->tcm_write || !owner->tcm_read ||
        !owner->cache_copy_and_clean || !stock_image(fw, size) || !owner->reset_held(owner->ctx)) return false;
    *attempt = A640_STARTED;
    for (unsigned pass = 0; pass < 2; pass++) {
        size_t at = 0;
        for (size_t i = 0; i < SEGMENTS; i++) {
            const struct segment *s = &segments[i];
            const uint8_t *data = fw + at + 16;
            at += 16 + s->bytes;
            if (s->region == A640_ICACHE || s->region == A640_DCACHE) {
                if (!pass && !owner->cache_copy_and_clean(owner->ctx, s->region, s->region_offset,
                        data, s->bytes)) return false;
                continue;
            }
            for (uint32_t n = 0; n < s->bytes; n += 4) {
                uint32_t offset = s->region_offset + n, word = le32(data + n), readback = 0;
                if (!pass) {
                    if (!owner->tcm_write(owner->ctx, s->region, offset, word)) return false;
                } else if (!owner->tcm_read(owner->ctx, s->region, offset, &readback) || readback != word) {
                    return false;
                }
            }
        }
    }
    *attempt = A640_VERIFIED;
    return true;
}

/* Only the normal graphics CP registers, in dwords relative to GPU base. */
enum { CP_RBBM_IRQ = 0x201, CP_STATUS = 0x210, CP_BASE = 0x800, CP_CNTL = 0x802,
    CP_RPTR = 0x806, CP_WPTR = 0x807, CP_FAULT = 0x821, RING_WORDS = 8192,
    RING_IOVA = 0x01000000, SCRATCH_IOVA = 0x01200000, FENCE_BYTE = 0x80,
    MARKER = 0x600dc0de, PACKET_WORDS = 9 };
/* 0x40 is the runtime fence and is also advanced by CPU recovery. */
static bool
cp_snapshot(const struct a640_cp_mapping *m, struct a640_cp_sample *s)
{
    if (!m->lease(m->ctx, &s->generation, &s->context_fsr)) return false;
    s->rb_lo = m->gpu[CP_BASE];
    s->rb_hi = m->gpu[CP_BASE + 1];
    s->rb_cntl = m->gpu[CP_CNTL];
    s->rptr = m->gpu[CP_RPTR];
    s->wptr = m->gpu[CP_WPTR];
    s->rbbm_status = m->gpu[CP_STATUS];
    s->cp_fault = m->gpu[CP_FAULT];
    s->irq = m->gpu[CP_RBBM_IRQ];
    uint64_t end_generation;
    uint32_t end_fsr;
    if (!m->lease(m->ctx, &end_generation, &end_fsr)) return false;
    bool same_generation = s->generation == end_generation;
    s->generation = end_generation;
    s->context_fsr |= end_fsr;
    /* RBBM IRQ bits from KGSL a6xx_reg.h: CP AHB, GPC, CP HW, hang,
     * UCHE out-of-bounds, UCHE trap, TSB write. Completion IRQs may be set. */
    const uint32_t error_irq = (1u << 1) | (1u << 7) | (1u << 9) | (1u << 23) |
        (1u << 24) | (1u << 25) | (1u << 28);
    return same_generation && !s->context_fsr && !s->cp_fault && !(s->irq & error_irq) &&
        s->rb_lo == RING_IOVA && !s->rb_hi && (s->rb_cntl & 0x3f) == 12 &&
        s->rptr < RING_WORDS && s->wptr < RING_WORDS;
}

static bool
cp_read_scratch(const struct a640_cp_mapping *m, struct a640_smoke_result *r)
{
    if (!m->invalidate_scratch(m->ctx, FENCE_BYTE, 4)) return false;
    r->fence = m->scratch[FENCE_BYTE / 4];
    if (!m->invalidate_scratch(m->ctx, 0, 4)) return false;
    r->marker = m->scratch[0];
    return true;
}

static bool
cp_disjoint(const struct a640_cp_mapping *m)
{
    const uintptr_t ring = (uintptr_t)m->ring, scratch = (uintptr_t)m->scratch;
    return ring <= scratch ? scratch - ring >= m->ring_bytes : ring - scratch >= m->scratch_bytes;
}

static bool
cp_idle(const struct a640_cp_sample *s)
{
    /* The read of RBBM_STATUS can itself set CP_AHB_BUSY_CX_MASTER. */
    return s->rptr == s->wptr && !(s->rbbm_status & ~1u);
}

/* Order shared DMA memory and MMIO across the outer-shareable domain. */
static void
a640_dma_barrier(void)
{
#ifdef __aarch64__
    __asm__ volatile("dmb osh" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

bool
a640_smoke_mapped(const struct a640_board *board, enum a640_attempt *attempt,
    const struct a640_cp_mapping *m, struct a640_smoke_result *r)
{
    if (board != &cepheus || !attempt || *attempt != A640_NEW || !r || !m || !m->gpu ||
        !m->ring || !m->scratch || !m->last_fence || *m->last_fence == UINT32_MAX ||
        ((uintptr_t)m->gpu & 3) || (((uintptr_t)m->ring | (uintptr_t)m->scratch) & 63) ||
        m->gpu_bytes < (CP_FAULT + 1) * 4 || m->ring_bytes != 4 * RING_WORDS ||
        m->scratch_bytes != 4096 || !cp_disjoint(m) || !m->lease || !m->clean ||
        !m->invalidate_scratch || !m->delay_us) return false;
    *r = (struct a640_smoke_result){ 0 };
    if (!cp_snapshot(m, &r->before) || !cp_idle(&r->before)) return false;
    *attempt = A640_STARTED;
    m->scratch[0] = m->scratch[FENCE_BYTE / 4] = 0;
    if (!m->clean(m->ctx, A640_SCRATCH, 0, 4) || !m->clean(m->ctx, A640_SCRATCH, FENCE_BYTE, 4) ||
        !cp_read_scratch(m, r) || r->marker || r->fence) return false;

    r->expected_fence = ++*m->last_fence;
    uint32_t words[PACKET_WORDS] = {
        0x703d8003, SCRATCH_IOVA, 0, MARKER, /* CP_MEM_WRITE, 3 dwords */
        0x70460004, 0x04, SCRATCH_IOVA + FENCE_BYTE, 0, r->expected_fence, /* CACHE_FLUSH_TS */
    };
    uint32_t at = r->before.wptr, tail = RING_WORDS - at;
    r->target_wptr = (at + PACKET_WORDS) % RING_WORDS;
    for (unsigned i = 0; i < PACKET_WORDS; i++) m->ring[(at + i) % RING_WORDS] = words[i];
    uint32_t first = tail > PACKET_WORDS ? PACKET_WORDS : tail;
    if (!m->clean(m->ctx, A640_RING, 4u * at, 4u * first) ||
        (first < PACKET_WORDS && !m->clean(m->ctx, A640_RING, 0, 4u * (PACKET_WORDS - first)))) return false;
    /* Revalidate the idle ring before the sole MMIO write. */
    if (!cp_snapshot(m, &r->after) || r->after.generation != r->before.generation ||
        !cp_idle(&r->after) || r->after.wptr != at) return false;
    a640_dma_barrier();
    m->gpu[CP_WPTR] = r->target_wptr;
    a640_dma_barrier();
    r->submitted = true;
    for (unsigned i = 0; i < 20000; i++) {
        r->polls++;
        if (!cp_read_scratch(m, r) || !cp_snapshot(m, &r->after) ||
            r->after.generation != r->before.generation || r->after.wptr != r->target_wptr) return false;
        if (r->fence && r->fence != r->expected_fence) return false;
        if (r->fence == r->expected_fence && r->marker == MARKER && cp_idle(&r->after)) {
            *attempt = A640_VERIFIED;
            return true;
        }
        m->delay_us(m->ctx, 100);
    }
    return false;
}

/* Donor legacy CM3 and HFI handshakes, steps 15 and 16. Only the GMU's own
 * ordinary registers are sampled. The caller configures its PDC and RSCC. */
enum {
    CM3_RESET = 4 * 0x5000, FW_RESULT = 4 * 0x501c, HFI_STATUS = 4 * 0x5180,
    HFI_TABLE_INFO = 4 * 0x5184, HFI_TABLE_ADDRESS = 4 * 0x5185,
};
static bool
reg_is(const struct a640_gmu_start_owner *o, uint32_t reg, uint32_t expected)
{
    uint32_t value;
    return o->read(o->ctx, reg, &value) && value == expected;
}

bool
a640_start_gmu_hfi(const struct a640_board *board, enum a640_attempt firmware,
    enum a640_attempt *attempt, const struct a640_gmu_start_owner *o, struct a640_boot_result *r)
{
    if (board != &cepheus || firmware != A640_VERIFIED || !attempt || *attempt != A640_NEW ||
        !o || !r || !o->ready || !o->read || !o->release_cm3_reset || !o->start_hfi_queues ||
        !o->space_healthy || !o->delay_us) return false;
    *r = (struct a640_boot_result){ 0 };
    if (!o->ready(o->ctx) || !o->space_healthy(o->ctx) || !reg_is(o, CM3_RESET, 1) ||
        !reg_is(o, FW_RESULT, 0) || !reg_is(o, HFI_STATUS, 0) || !reg_is(o, HFI_TABLE_INFO, 1) ||
        !reg_is(o, HFI_TABLE_ADDRESS, A640_HFI_ADDRESS)) return false;
    *attempt = A640_STARTED;
    if (!o->release_cm3_reset(o->ctx)) return false;
    do {
        o->delay_us(o->ctx, 100);
        r->fw_polls++;
        if (!o->space_healthy(o->ctx) || !o->read(o->ctx, FW_RESULT, &r->fw_result)) return false;
    } while (r->fw_result != 0xbabeface && r->fw_polls < 5000);
    if (r->fw_result != 0xbabeface || !o->start_hfi_queues(o->ctx)) return false;
    do {
        o->delay_us(o->ctx, 100);
        r->hfi_polls++;
        if (!o->space_healthy(o->ctx) || !o->read(o->ctx, HFI_STATUS, &r->hfi_status)) return false;
    } while (!(r->hfi_status & 1) && r->hfi_polls < 5000);
    if (!(r->hfi_status & 1)) return false;
    *attempt = A640_VERIFIED;
    return true;
}


enum { HFI_RING_WORDS = QUEUE_BYTES / 4, PERF_WORDS = sizeof(struct hfi_perf_table) / 4 };
_Static_assert(PERF_WORDS == 59 && HFI_RING_WORDS == 1024, "stock HFI v2 geometry");


static bool
idle_hfi_ring(const volatile struct a640_hfi_queue *queue, unsigned n, uint32_t *cursor)
{
    const uint32_t read = queue->read, write = queue->write;
    *cursor = write;
    return queue->status == 1 && queue->start == A640_HFI_ADDRESS + QUEUE_OFFSET + n * QUEUE_BYTES &&
        queue->type == ((10u << 8) | n) && queue->words == HFI_RING_WORDS &&
        read == write && write < HFI_RING_WORDS && !(write & 3);
}

static enum a640_perf_status
take_perf_ack(volatile struct a640_hfi_queue *rx, const volatile uint32_t *data,
    uint32_t start, struct a640_perf_result *r)
{
    const uint32_t end = rx->write;
    if (rx->read != start || end >= HFI_RING_WORDS || (end & 3) || end == start) return A640_PERF_PROTOCOL;
    a640_dma_barrier(); /* firmware published end after its message */
    r->response = data[start];
    unsigned count = (r->response >> 8) & 0xff;
    unsigned available = (end + HFI_RING_WORDS - start) % HFI_RING_WORDS;
    /* Three fixed words and at most sixteen optional payload words. This
     * exclusive first command permits a single padded ACK on the MSG queue. */
    if (count < 3 || count > 19 || ((count + 3u) & ~3u) != available ||
        ((r->response >> 16) & 0xf) != 1) return A640_PERF_PROTOCOL;
    r->echoed_request = data[(start + 1) % HFI_RING_WORDS];
    r->verdict = data[(start + 2) % HFI_RING_WORDS];
    if (r->echoed_request != r->request) return A640_PERF_PROTOCOL;
    a640_dma_barrier();
    rx->read = end;
    a640_dma_barrier();
    return r->verdict ? A640_PERF_REJECTED : A640_PERF_OK;
}

enum a640_perf_status
a640_send_first_perf(const struct a640_board *board, enum a640_attempt hfi_boot,
    enum a640_attempt *attempt, const struct a640_arc_rail *rails, const struct a640_perf_owner *o,
    struct a640_perf_result *r)
{
    if (!r || !attempt || *attempt != A640_NEW) return A640_PERF_PRECONDITION;
    *r = (struct a640_perf_result){ 0 };
    if (board != &cepheus || hfi_boot != A640_VERIFIED ||
        !rails || !o || !o->uncached_page || o->page_bytes != A640_HFI_BYTES ||
        (uintptr_t)o->uncached_page % _Alignof(uint32_t) || !o->sample || !o->notify_gmu ||
        !o->clear_msgq || !o->delay_us) return A640_PERF_PRECONDITION;
    struct hfi_perf_table perf;
    if (!adreno640_build_perf(rails, &perf)) return A640_PERF_PRECONDITION;
    bool pending = false;
    if (!o->sample(o->ctx, &r->version, &pending)) return A640_PERF_IO;
    if (pending || r->version != 0x20000001) return A640_PERF_PRECONDITION;
    a640_dma_barrier();
    uint32_t write, read;
    volatile struct a640_hfi_table *table = o->uncached_page;
    if (table->version || table->words != sizeof(*table) / 4 || table->first_queue != 6 ||
        table->queue_words != sizeof(struct a640_hfi_queue) / 4 || table->queues != 3 || table->active != 3 ||
        !idle_hfi_ring(&table->queue[0], 0, &write) || !idle_hfi_ring(&table->queue[1], 1, &read)) return A640_PERF_LAYOUT;

    volatile uint32_t *cmd = (volatile uint32_t *)o->uncached_page + QUEUE_OFFSET / 4;
    volatile uint32_t *response = cmd + HFI_RING_WORDS;
    r->request = perf.header = (1u << 20) | (PERF_WORDS << 8) | 4;
    uint32_t words[PERF_WORDS];
    memcpy(words, &perf, sizeof(words));
    *attempt = A640_STARTED;
    for (unsigned i = 0; i < PERF_WORDS; i++) cmd[(write + i) % HFI_RING_WORDS] = words[i];
    cmd[(write + PERF_WORDS) % HFI_RING_WORDS] = 0xfafafafa;
    a640_dma_barrier();
    table->queue[0].write = (write + PERF_WORDS + 1) % HFI_RING_WORDS;
    a640_dma_barrier();
    if (!o->notify_gmu(o->ctx)) return A640_PERF_IO;
    for (unsigned i = 0; i < 1000; i++) {
        r->polls++;
        if (!o->sample(o->ctx, &r->version, &pending) || r->version != 0x20000001) return A640_PERF_IO;
        if (pending) {
            if (!o->clear_msgq(o->ctx)) return A640_PERF_IO;
            a640_dma_barrier();
            enum a640_perf_status status = take_perf_ack(&table->queue[1], response, read, r);
            if (status == A640_PERF_OK) *attempt = A640_VERIFIED;
            return status;
        }
        o->delay_us(o->ctx, 100);
    }
    return A640_PERF_TIMEOUT;
}

/* Word indices relative to the GMU aperture. KGSL's GPU-relative numbers
 * for these registers differ by (0x02c6a000 - 0x02c00000) / 4. */
enum { HFI_VERSION_WORD = 0x5181, MSGQ_CLEAR_WORD = 0x5191, MSGQ_STATUS_WORD = 0x5192,
    MSGQ_NOTIFY_WORD = 0x5194 };
struct perf_binding { const struct a640_perf_mapping *mem; };
static bool
mapped_perf_sample(void *ctx, uint32_t *version, bool *pending)
{
    const struct a640_perf_mapping *m = ((struct perf_binding *)ctx)->mem;
    if (!m->lease_healthy(m->ctx) || m->gmu[FW_RESULT / 4] != 0xbabeface ||
        !(m->gmu[HFI_STATUS / 4] & 1)) return false;
    *version = m->gmu[HFI_VERSION_WORD];
    *pending = (m->gmu[MSGQ_STATUS_WORD] & 1) != 0;
    return true;
}
static bool
mapped_perf_notify(void *ctx)
{
    const struct a640_perf_mapping *m = ((struct perf_binding *)ctx)->mem;
    if (!m->lease_healthy(m->ctx)) return false;
    m->gmu[MSGQ_NOTIFY_WORD] = 1;
    a640_dma_barrier();
    return true;
}
static bool
mapped_perf_clear(void *ctx)
{
    const struct a640_perf_mapping *m = ((struct perf_binding *)ctx)->mem;
    if (!m->lease_healthy(m->ctx)) return false;
    m->gmu[MSGQ_CLEAR_WORD] = 1;
    a640_dma_barrier();
    return true;
}
static void
mapped_perf_delay(void *ctx, unsigned us)
{
    const struct a640_perf_mapping *m = ((struct perf_binding *)ctx)->mem;
    m->delay_us(m->ctx, us);
}
enum a640_perf_status
a640_send_first_perf_mapped(const struct a640_board *board, enum a640_attempt boot, enum a640_attempt *attempt,
    const struct a640_arc_rail *rails, const struct a640_perf_mapping *m, struct a640_perf_result *r)
{
    if (!m || !m->gmu || (uintptr_t)m->gmu % _Alignof(uint32_t) ||
        m->gmu_bytes < (MSGQ_NOTIFY_WORD + 1) * 4 || !m->lease_healthy || !m->delay_us)
        return A640_PERF_PRECONDITION;
    struct perf_binding binding = { m };
    const struct a640_perf_owner owner = { &binding, m->hfi, m->hfi_bytes,
        mapped_perf_sample, mapped_perf_notify, mapped_perf_clear, mapped_perf_delay };
    return a640_send_first_perf(board, boot, attempt, rails, &owner, r);
}
