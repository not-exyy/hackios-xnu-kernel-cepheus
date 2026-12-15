/* SPDX-License-Identifier: APSL-2.0 */
#ifndef CEPHEUS_DONOR_BACKEND_H
#define CEPHEUS_DONOR_BACKEND_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "profile.h"
const struct a640_board *a640_choose_board(const char *device_type, size_t length,
    uint32_t soc, uint32_t revision, uint32_t chip);

/* Initialize a fresh exclusive page before GMU ownership; caller synchronizes
 * it for DMA before publishing. The returned table contains only fixed IOVAs. */
bool a640_prepare_hfi_page(const struct a640_board *, void *memory, size_t bytes);

/* The caller serializes each exclusive boot attempt, owns both mappings,
 * keeps the exact image immutable, and holds CX/clocks and GMU reset throughout.
 * TCM offsets are relative to the named TCM, and cache offsets to the named
 * pre-mapped GMU cache object. No arbitrary bus address is accepted here. */
enum a640_region { A640_ITCM, A640_ICACHE, A640_DTCM, A640_DCACHE };
struct a640_load_owner {
    void *ctx;
    bool (*reset_held)(void *);
    bool (*tcm_write)(void *, enum a640_region, uint32_t, uint32_t);
    bool (*tcm_read)(void *, enum a640_region, uint32_t, uint32_t *);
    bool (*cache_copy_and_clean)(void *, enum a640_region, uint32_t, const uint8_t *, size_t);
};

enum a640_attempt { A640_NEW, A640_STARTED, A640_VERIFIED };
bool a640_load_stock_gmu(const struct a640_board *, enum a640_attempt *,
    const struct a640_load_owner *, const uint8_t *firmware, size_t bytes);

/* Exclusive owner has configured normal, translated legacy GMU memory, the
 * stock log and HFI page, clocks, power, and board-specific PDC/RSCC state.
 * Read is scoped to its GMU register aperture, with byte offsets. Only two
 * narrowly typed writes exist. An uncertain write or response consumes the
 * attempt and the owner must retain its resources until confirmed quiescent. */
struct a640_gmu_start_owner {
    void *ctx;
    bool (*ready)(void *);
    bool (*read)(void *, uint32_t byte_offset, uint32_t *);
    bool (*release_cm3_reset)(void *);
    bool (*start_hfi_queues)(void *);
    bool (*space_healthy)(void *);
    void (*delay_us)(void *, unsigned);
};
struct a640_boot_result { uint32_t fw_result, hfi_status; unsigned fw_polls, hfi_polls; };
bool a640_start_gmu_hfi(const struct a640_board *, enum a640_attempt firmware,
    enum a640_attempt *attempt, const struct a640_gmu_start_owner *, struct a640_boot_result *);

/* Owner keeps the normal translated ring, scratch page and GPU aperture
 * alive and exclusive through retirement or verified quiescence. Both GPU
 * IOVAs refer to distinct physical allocations and CPU aliases. No other
 * software may write scratch offset 0x80. lease samples the reset generation
 * and actual FSR of the bound graphics context, and fails if ownership or
 * normal CP/power/translation is lost. Serialize recovery with this lease.
 * The caller keeps last_fence for the lifetime of any possible stale writer,
 * including across CP reset. It cannot wrap. */
enum a640_dma_object { A640_RING, A640_SCRATCH };
struct a640_cp_mapping {
    void *ctx;
    volatile uint32_t *gpu, *ring, *scratch;
    size_t gpu_bytes, ring_bytes, scratch_bytes;
    uint32_t *last_fence;
    bool (*lease)(void *, uint64_t *generation, uint32_t *context_fsr);
    bool (*clean)(void *, enum a640_dma_object, size_t offset, size_t bytes);
    bool (*invalidate_scratch)(void *, size_t offset, size_t bytes);
    void (*delay_us)(void *, unsigned);
};
struct a640_cp_sample {
    uint64_t generation;
    uint32_t context_fsr, cp_fault, rbbm_status, irq, rptr, wptr, rb_lo, rb_hi, rb_cntl;
};
struct a640_smoke_result {
    struct a640_cp_sample before, after;
    uint32_t marker, fence, expected_fence, target_wptr;
    unsigned polls;
    bool submitted;
};
bool a640_smoke_mapped(const struct a640_board *, enum a640_attempt *,
    const struct a640_cp_mapping *, struct a640_smoke_result *);
#endif
