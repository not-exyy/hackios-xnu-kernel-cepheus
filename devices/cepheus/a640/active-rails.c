#include "active-rails.h"

static unsigned maximum(unsigned a, unsigned b)
{
    return a > b ? a : b;
}

static bool valid_levels(const struct rx2_active_snapshot *s, struct rx2_levels levels)
{
    return levels.cx < s->cx_count && levels.mx < s->mx_count;
}

static bool valid_snapshot(const struct rx2_active_snapshot *s)
{
    if (!s->cx_count || s->cx_count > RX2_ARC_LEVELS ||
        !s->mx_count || s->mx_count > RX2_ARC_LEVELS || s->min_mx_for_cx[0] != 0)
        return false;
    for (unsigned cx = 0; cx < s->cx_count; ++cx) {
        if (s->min_mx_for_cx[cx] >= s->mx_count ||
            (cx && s->min_mx_for_cx[cx] < s->min_mx_for_cx[cx - 1]))
            return false;
    }
    return valid_levels(s, s->efi) && valid_levels(s, s->gpu) && valid_levels(s, s->applied) &&
           s->applied.mx >= s->min_mx_for_cx[s->applied.cx];
}

static struct rx2_levels target(const struct rx2_active_snapshot *s)
{
    unsigned cx = maximum(s->efi.cx, s->gpu.cx);
    unsigned mx = maximum(s->efi.mx, s->gpu.mx);
    return (struct rx2_levels){ cx, maximum(mx, s->min_mx_for_cx[cx]) };
}

enum rx2_rail_result rx2_rails_resync(struct rx2_active_rails *rails)
{
    if (!rails || !rails->owner.snapshot)
        return RX2_INVALID;
    if (rails->busy)
        return RX2_BUSY;
    if (rails->synchronized)
        return RX2_INVALID;

    struct rx2_active_snapshot snapshot = {
        .efi = {RX2_ARC_LEVELS, RX2_ARC_LEVELS},
        .gpu = {RX2_ARC_LEVELS, RX2_ARC_LEVELS},
        .applied = {RX2_ARC_LEVELS, RX2_ARC_LEVELS}
    };
    /* Missing fields must not silently become zero votes. */
    for (unsigned i = 0; i < RX2_ARC_LEVELS; ++i)
        snapshot.min_mx_for_cx[i] = UINT8_MAX;
    rails->busy = true;
    bool known = rails->owner.snapshot(rails->owner.context, &snapshot);
    rails->busy = false;
    if (!known || !valid_snapshot(&snapshot))
        return RX2_NEED_OWNER;

    struct rx2_levels desired = target(&snapshot);
    bool settled = snapshot.applied.cx == desired.cx && snapshot.applied.mx == desired.mx;
    /* A first handoff must explain every existing vote. A later interrupted
     * two-rail update can leave a known intermediate pair. */
    if (!settled && !rails->established)
        return RX2_NEED_OWNER;
    rails->state = snapshot;
    rails->established = true;
    rails->synchronized = true;
    return settled ? RX2_SETTLED : RX2_PENDING;
}

enum rx2_rail_result rx2_rails_bind(struct rx2_active_rails *rails, struct rx2_active_owner owner)
{
    if (!rails || !owner.snapshot || !owner.set_active)
        return RX2_INVALID;
    if (rails->busy)
        return RX2_BUSY;
    if (rails->owner.snapshot)
        return RX2_INVALID;
    rails->owner = owner;
    return rx2_rails_resync(rails);
}

static enum rx2_rail_result set_rail(struct rx2_active_rails *rails, enum rx2_rail rail,
                                    unsigned *current, unsigned level)
{
    if (*current == level)
        return RX2_SETTLED;
    switch (rails->owner.set_active(rails->owner.context, rail, level)) {
    case RX2_APPLIED:
        *current = level;
        return RX2_SETTLED;
    case RX2_NOT_APPLIED:
        return RX2_REJECTED;
    default:
        rails->synchronized = false;
        return RX2_NEED_OWNER;
    }
}

enum rx2_rail_result rx2_rails_reconcile(struct rx2_active_rails *rails)
{
    if (!rails)
        return RX2_INVALID;
    if (rails->busy)
        return RX2_BUSY;
    if (!rails->synchronized)
        return RX2_NEED_OWNER;

    struct rx2_levels desired = target(&rails->state);
    struct rx2_levels *applied = &rails->state.applied;
    enum rx2_rail_result result = RX2_SETTLED;
    rails->busy = true;
    if (desired.mx > applied->mx)
        result = set_rail(rails, RX2_MX, &applied->mx, desired.mx);
    if (result == RX2_SETTLED)
        result = set_rail(rails, RX2_CX, &applied->cx, desired.cx);
    if (result == RX2_SETTLED && desired.mx < applied->mx)
        result = set_rail(rails, RX2_MX, &applied->mx, desired.mx);
    rails->busy = false;
    return result;
}

enum rx2_rail_result rx2_rails_request(struct rx2_active_rails *rails,
                                       enum rx2_client client, struct rx2_levels levels)
{
    if (!rails)
        return RX2_INVALID;
    if (rails->busy)
        return RX2_BUSY;
    if (!rails->synchronized)
        return RX2_NEED_OWNER;
    if (!valid_levels(&rails->state, levels) || (client != RX2_EFI && client != RX2_GPU))
        return RX2_INVALID;

    if (client == RX2_EFI)
        rails->state.efi = levels;
    else
        rails->state.gpu = levels;
    return rx2_rails_reconcile(rails);
}
