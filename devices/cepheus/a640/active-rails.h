#ifndef RX2_ACTIVE_RAILS_H
#define RX2_ACTIVE_RAILS_H

#include <stdbool.h>
#include <stdint.h>

/* Ordered, resource-local ARC levels. The owner translates to its wire ABI. */
#define RX2_ARC_LEVELS 16
struct rx2_levels {
    unsigned cx, mx;
};

struct rx2_active_snapshot {
    struct rx2_levels efi, gpu, applied;
    unsigned cx_count, mx_count;
    uint8_t min_mx_for_cx[RX2_ARC_LEVELS];
};

enum rx2_rail { RX2_CX, RX2_MX };
enum rx2_client { RX2_EFI, RX2_GPU };
enum rx2_ack { RX2_UNCERTAIN, RX2_APPLIED, RX2_NOT_APPLIED };

struct rx2_active_owner {
    void *context;
    /* True only for an authoritative, quiesced snapshot (including late ACKs). */
    bool (*snapshot)(void *context, struct rx2_active_snapshot *out);
    /* Synchronous change to one ACTIVE vote. APPLIED confirms completion. */
    enum rx2_ack (*set_active)(void *context, enum rx2_rail rail, unsigned level);
};

enum rx2_rail_result {
    RX2_SETTLED, RX2_PENDING, RX2_REJECTED, RX2_NEED_OWNER,
    RX2_INVALID, RX2_BUSY
};

/* Zero-initialize once. Use one externally serialized instance per owner. */
struct rx2_active_rails {
    struct rx2_active_owner owner;
    struct rx2_active_snapshot state;
    bool established, synchronized, busy;
};

enum rx2_rail_result rx2_rails_bind(struct rx2_active_rails *rails, struct rx2_active_owner owner);
enum rx2_rail_result rx2_rails_resync(struct rx2_active_rails *rails);
enum rx2_rail_result rx2_rails_request(struct rx2_active_rails *rails,
                                       enum rx2_client client, struct rx2_levels levels);
enum rx2_rail_result rx2_rails_reconcile(struct rx2_active_rails *rails);

#endif
