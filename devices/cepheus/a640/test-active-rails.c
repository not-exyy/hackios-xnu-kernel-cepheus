#include "active-rails.h"
#include <assert.h>
#include <stdio.h>

struct step { enum rx2_rail rail; unsigned level; };
struct fixture {
    struct rx2_active_rails rails;
    struct rx2_active_snapshot owner;
    struct step steps[2];
    unsigned n, fail_at, captures;
    enum rx2_ack failure;
    bool available, lost_after_apply, check_reentry;
};

static bool snapshot(void *context, struct rx2_active_snapshot *out)
{
    struct fixture *f = context;
    ++f->captures;
    if (f->check_reentry)
        assert(rx2_rails_resync(&f->rails) == RX2_BUSY);
    if (!f->available)
        return false;
    *out = f->owner;
    return true;
}

static enum rx2_ack write_active(void *context, enum rx2_rail rail, unsigned level)
{
    struct fixture *f = context;
    assert(f->n < 2);
    f->steps[f->n++] = (struct step){rail, level};
    if (f->check_reentry) {
        assert(rx2_rails_request(&f->rails, RX2_EFI, (struct rx2_levels){0}) == RX2_BUSY);
        assert(rx2_rails_reconcile(&f->rails) == RX2_BUSY);
        assert(rx2_rails_resync(&f->rails) == RX2_BUSY);
    }
    enum rx2_ack ack = f->n == f->fail_at ? f->failure : RX2_APPLIED;
    if (ack == RX2_APPLIED || (ack == RX2_UNCERTAIN && f->lost_after_apply)) {
        if (rail == RX2_CX)
            f->owner.applied.cx = level;
        else
            f->owner.applied.mx = level;
        assert(f->owner.applied.mx >= f->owner.min_mx_for_cx[f->owner.applied.cx]);
    }
    return ack;
}

static struct fixture base(void)
{
    return (struct fixture){
        .available = true, .check_reentry = true,
        .owner = { .cx_count = 4, .mx_count = 4, .min_mx_for_cx = {0, 1, 1, 3} }
    };
}

static enum rx2_rail_result bind(struct fixture *f)
{
    return rx2_rails_bind(&f->rails, (struct rx2_active_owner){f, snapshot, write_active});
}

static void expect(struct fixture *f, unsigned n, enum rx2_rail r, unsigned level)
{
    assert(f->n > n && f->steps[n].rail == r && f->steps[n].level == level);
}

static void change(struct fixture *f, enum rx2_client client, unsigned cx, unsigned mx)
{
    f->n = 0;
    assert(rx2_rails_request(&f->rails, client, (struct rx2_levels){cx, mx}) == RX2_SETTLED);
}

static void live_clients(void)
{
    struct fixture f = base();
    f.owner.efi = f.owner.applied = (struct rx2_levels){1, 1};
    assert(bind(&f) == RX2_SETTLED && f.n == 0);
    change(&f, RX2_GPU, 3, 0);
    assert(f.n == 2);
    expect(&f, 0, RX2_MX, 3);
    expect(&f, 1, RX2_CX, 3);
    change(&f, RX2_EFI, 2, 2);
    assert(f.n == 0);
    change(&f, RX2_GPU, 0, 0);
    assert(f.n == 2);
    expect(&f, 0, RX2_CX, 2);
    expect(&f, 1, RX2_MX, 2);
    change(&f, RX2_GPU, 0, 2);
    change(&f, RX2_EFI, 0, 0);
    assert(f.n == 1);
    expect(&f, 0, RX2_CX, 0);
    change(&f, RX2_GPU, 0, 0);
    assert(f.n == 1);
    expect(&f, 0, RX2_MX, 0);
    change(&f, RX2_GPU, 0, 0);
    assert(f.n == 0);

    change(&f, RX2_GPU, 2, 1);
    change(&f, RX2_EFI, 3, 0);
    assert(f.n == 2);
    expect(&f, 0, RX2_MX, 3);
    expect(&f, 1, RX2_CX, 3);
    change(&f, RX2_EFI, 0, 0);
    assert(f.n == 2);
    expect(&f, 0, RX2_CX, 2);
    expect(&f, 1, RX2_MX, 1);
    change(&f, RX2_GPU, 0, 0);
    assert(f.n == 2);
}

static void interrupted(bool lower, unsigned failed, bool actually_applied, enum rx2_ack ack)
{
    struct fixture f = base();
    struct rx2_levels start = lower ? (struct rx2_levels){3, 3} : (struct rx2_levels){0, 0};
    struct rx2_levels end = lower ? (struct rx2_levels){0, 0} : (struct rx2_levels){3, 3};
    f.owner.gpu = f.owner.applied = start;
    assert(bind(&f) == RX2_SETTLED);
    f.fail_at = failed;
    f.failure = ack;
    f.lost_after_apply = actually_applied;
    enum rx2_rail_result result = rx2_rails_request(&f.rails, RX2_GPU, end);
    assert(f.n == failed);
    if (ack == RX2_NOT_APPLIED) {
        assert(result == RX2_REJECTED);
        assert(f.rails.state.applied.cx == f.owner.applied.cx);
        assert(f.rails.state.applied.mx == f.owner.applied.mx);
    } else {
        assert(result == RX2_NEED_OWNER);
        assert(rx2_rails_reconcile(&f.rails) == RX2_NEED_OWNER);
        assert(rx2_rails_request(&f.rails, RX2_EFI, end) == RX2_NEED_OWNER);
        assert(f.rails.state.efi.cx == 0 && f.rails.state.efi.mx == 0);
        assert(bind(&f) == RX2_INVALID);
        f.available = false; /* A late reply still might change the hardware. */
        assert(rx2_rails_resync(&f.rails) == RX2_NEED_OWNER);
        assert(rx2_rails_reconcile(&f.rails) == RX2_NEED_OWNER);
        assert(f.n == failed);
        f.owner.gpu = end; /* The owner confirms the accepted GPU intent. */
        f.available = true;
        result = rx2_rails_resync(&f.rails);
        assert(result == ((failed == 2 && actually_applied) ? RX2_SETTLED : RX2_PENDING));
        assert(f.n == failed);
    }
    f.n = f.fail_at = 0;
    assert(rx2_rails_reconcile(&f.rails) == RX2_SETTLED);
    assert(f.n == 2 - failed + (actually_applied ? 0u : 1u));
    assert(f.owner.applied.cx == end.cx && f.owner.applied.mx == end.mx);
}

static void invalid_inputs(void)
{
    struct fixture f = base();
    f.available = false;
    assert(bind(&f) == RX2_NEED_OWNER);
    f.available = true;
    f.owner.applied.mx = 2;
    assert(rx2_rails_resync(&f.rails) == RX2_NEED_OWNER); /* unexplained vote */
    f.owner.applied.mx = 0;
    f.owner.min_mx_for_cx[2] = 0;
    assert(rx2_rails_resync(&f.rails) == RX2_NEED_OWNER);
    f.owner.min_mx_for_cx[2] = 4;
    assert(rx2_rails_resync(&f.rails) == RX2_NEED_OWNER);
    f.owner.min_mx_for_cx[2] = 1;
    f.owner.cx_count = RX2_ARC_LEVELS + 1;
    assert(rx2_rails_resync(&f.rails) == RX2_NEED_OWNER);
    f.owner.cx_count = 4;
    assert(rx2_rails_resync(&f.rails) == RX2_SETTLED);
    assert(rx2_rails_request(&f.rails, RX2_GPU, (struct rx2_levels){4, 1}) == RX2_INVALID);
    assert(rx2_rails_request(&f.rails, RX2_EFI, (struct rx2_levels){0, 4}) == RX2_INVALID);
    assert(rx2_rails_request(&f.rails, (enum rx2_client)5, (struct rx2_levels){0}) == RX2_INVALID);
    assert(f.n == 0);
}

static void changed_owner_intents(void)
{
    struct fixture f = base();
    assert(bind(&f) == RX2_SETTLED);
    f.fail_at = 2;
    f.failure = RX2_UNCERTAIN;
    assert(rx2_rails_request(&f.rails, RX2_GPU, (struct rx2_levels){3, 0}) == RX2_NEED_OWNER);
    assert(f.n == 2 && f.owner.applied.mx == 3 && f.owner.applied.cx == 0);
    /* While the broker was frozen, the provider revoked GPU and obtained a
     * new EFI request. A fresh authoritative snapshot supersedes old intents. */
    f.owner.efi = (struct rx2_levels){2, 0};
    f.owner.gpu = (struct rx2_levels){0};
    assert(rx2_rails_resync(&f.rails) == RX2_PENDING && f.n == 2);
    f.n = f.fail_at = 0;
    assert(rx2_rails_reconcile(&f.rails) == RX2_SETTLED && f.n == 2);
    expect(&f, 0, RX2_CX, 2);
    expect(&f, 1, RX2_MX, 1);
}

static void all_transitions(void)
{
    /* Every pair of direct requests, including mixed-direction transitions. */
    for (unsigned from = 0; from < 16; ++from) {
        for (unsigned to = 0; to < 16; ++to) {
            struct fixture f = base();
            f.owner.efi = (struct rx2_levels){from / 4, from % 4};
            f.owner.applied = f.owner.efi;
            unsigned floor = f.owner.min_mx_for_cx[f.owner.efi.cx];
            if (f.owner.applied.mx < floor)
                f.owner.applied.mx = floor;
            assert(bind(&f) == RX2_SETTLED);
            change(&f, RX2_EFI, to / 4, to % 4);
            unsigned mx = f.owner.min_mx_for_cx[to / 4];
            assert(f.owner.applied.cx == to / 4);
            assert(f.owner.applied.mx == (to % 4 > mx ? to % 4 : mx));
        }
    }
}

int main(void)
{
    invalid_inputs();
    live_clients();
    changed_owner_intents();
    all_transitions();
    for (unsigned direction = 0; direction < 2; ++direction) {
        for (unsigned step = 1; step <= 2; ++step) {
            interrupted(direction, step, false, RX2_NOT_APPLIED);
            interrupted(direction, step, false, RX2_UNCERTAIN);
            interrupted(direction, step, true, RX2_UNCERTAIN);
        }
    }
    puts("PASS active rails: EFI/GPU, parent ordering, 256 transitions, 12 interrupted transitions, owner resync");
}
