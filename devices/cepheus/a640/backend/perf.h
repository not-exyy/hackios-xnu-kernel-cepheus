/* SPDX-License-Identifier: APSL-2.0 */
#ifndef CEPHEUS_A640_PERF_H
#define CEPHEUS_A640_PERF_H
#include "backend.h"
struct a640_arc_rail;

/* Owner holds power, normal GMU translation, the uncached HFI page and
 * exclusive ownership of the first transaction of this GMU reset epoch.
 * Both IRQ callbacks act only on MSGQ bit 0; other IRQs belong to the owner.
 * sample returns false on a lost lease, faults, or unavailable registers. */
struct a640_perf_owner {
    void *ctx;
    volatile void *uncached_page;
    size_t page_bytes;
    bool (*sample)(void *, uint32_t *hfi_version, bool *msgq_pending);
    bool (*notify_gmu)(void *);
    bool (*clear_msgq)(void *);
    void (*delay_us)(void *, unsigned);
};

enum a640_perf_status {
    A640_PERF_OK, A640_PERF_PRECONDITION, A640_PERF_LAYOUT, A640_PERF_IO,
    A640_PERF_TIMEOUT, A640_PERF_PROTOCOL, A640_PERF_REJECTED,
};
struct a640_perf_result {
    uint32_t request, response, echoed_request, verdict, version;
    unsigned polls;
};
enum a640_perf_status a640_send_first_perf(const struct a640_board *,
    enum a640_attempt hfi_boot, enum a640_attempt *attempt,
    const struct a640_arc_rail *rails, const struct a640_perf_owner *,
    struct a640_perf_result *);
/* Native binding to existing XNU mappings. gmu points to the GMU device
 * aperture (base 0x02c6a000), hfi to the uncached 16 KiB HFI allocation.
 * The owner retains both, the exclusive IRQ and first command for this epoch.
 * lease_healthy checks power, active normal translation and lack of faults.
 * The owner serializes relinquish with the complete call. */
struct a640_perf_mapping {
    void *ctx;
    volatile uint32_t *gmu;
    size_t gmu_bytes;
    volatile void *hfi;
    size_t hfi_bytes;
    bool (*lease_healthy)(void *);
    void (*delay_us)(void *, unsigned);
};
enum a640_perf_status a640_send_first_perf_mapped(const struct a640_board *,
    enum a640_attempt hfi_boot, enum a640_attempt *attempt, const struct a640_arc_rail *rails,
    const struct a640_perf_mapping *, struct a640_perf_result *);
#endif
