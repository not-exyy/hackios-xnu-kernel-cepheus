/* SPDX-License-Identifier: APSL-2.0 */
#include "perf.h"
#include "../hfi-plan.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum reply { GOOD, FULL_ACK, WRONG_ECHO, V1_ACK, SHORT, TRUNCATED, EXTRA, INVALID_END, NACK,
    LATE, NO_REPLY, STALE_IRQ, WRONG_VERSION, LOST_VERSION, BAD_NOTIFY, BAD_CLEAR, LOST_LEASE };
struct mock {
    uint32_t page[4096];
    enum reply mode;
    unsigned posted, cleared, delay;
    bool pending;
};
enum { CMD_R = 16, CMD_W = 17, RX_R = 28, RX_W = 29, CMD = 212, RX = CMD + 1024 };
static const struct a640_arc_rail rails[3] = {
    {11, {0,16,48,64,128,192,224,256,320,384,416}},
    {8, {0,16,64,128,192,256,384,416}},
    {8, {0,16,128,192,256,320,384,416}},
};
static bool sample(void *ctx, uint32_t *version, bool *pending)
{
    struct mock *m = ctx;
    *version = m->mode == WRONG_VERSION || (m->posted && m->mode == LOST_VERSION) ? 0x10000001 : 0x20000001;
    *pending = m->mode == STALE_IRQ || (m->pending && (m->mode != LATE || m->delay >= 5));
    return !(m->posted && m->mode == LOST_LEASE);
}
static bool notify(void *ctx)
{
    struct mock *m = ctx;
    m->posted++;
    assert(m->posted == 1);
    uint32_t at = m->page[CMD_R];
    assert(m->page[CMD_W] == (at + 60) % 1024);
    const uint32_t header = m->page[CMD + at];
    assert(header == 0x00103b04);
    assert(m->page[CMD + (at + 18) % 1024] == 0x01000407);
    assert(m->page[CMD + (at + 20) % 1024] == 585000);
    assert(m->page[CMD + (at + 53) % 1024] == 0x00400202);
    struct hfi_perf_table table;
    assert(adreno640_build_perf(rails, &table));
    table.header = header;
    uint32_t expected[59];
    memcpy(expected, &table, sizeof(expected));
    for (unsigned i = 0; i < 59; i++) assert(m->page[CMD + (at + i) % 1024] == expected[i]);
    assert(m->page[CMD + (at + 59) % 1024] == 0xfafafafa);
    if (m->mode == BAD_NOTIFY) return false;
    m->page[CMD_R] = m->page[CMD_W];
    if (m->mode == NO_REPLY) return true;
    uint32_t start = m->page[RX_R];
    unsigned words = m->mode == FULL_ACK ? 19 : m->mode == SHORT ? 2 : m->mode == TRUNCATED ? 7 : 3;
    unsigned available = m->mode == EXTRA ? 8 : m->mode == FULL_ACK ? 20 : 4;
    /* An HFI v2 ACK is recognized by type and echoed request, not ACK id 126. */
    m->page[RX + start] = 4 | words << 8 | (m->mode == V1_ACK ? 2u : 1u) << 16;
    m->page[RX + (start + 1) % 1024] = m->mode == WRONG_ECHO ? header ^ 1 : header;
    m->page[RX + (start + 2) % 1024] = m->mode == NACK ? 0x9 : 0;
    m->page[RX_W] = m->mode == INVALID_END ? 1024 : (start + available) % 1024;
    m->pending = true;
    return true;
}
static bool clear(void *ctx)
{
    struct mock *m = ctx;
    assert(m->pending && !m->cleared);
    m->cleared++;
    m->pending = false;
    return m->mode != BAD_CLEAR;
}
static void delay(void *ctx, unsigned us)
{
    assert(us == 100);
    ((struct mock *)ctx)->delay++;
}

static void check(const struct a640_board *board, enum reply mode, enum a640_perf_status expected)
{
    struct mock m = { .mode = mode };
    assert(a640_prepare_hfi_page(board, m.page, sizeof(m.page)));
    m.page[CMD_R] = m.page[CMD_W] = 1016;
    m.page[RX_R] = m.page[RX_W] = 1020;
    struct a640_perf_owner owner = { &m, m.page, sizeof(m.page), sample, notify, clear, delay };
    struct a640_perf_result r;
    enum a640_attempt state = A640_NEW;
    assert(a640_send_first_perf(board, A640_VERIFIED, &state, rails, &owner, &r) == expected);
    if (expected == A640_PERF_PRECONDITION) {
        assert(!m.posted && state == A640_NEW && m.page[CMD_W] == 1016);
        return;
    }
    assert(r.request == 0x103b04 && m.posted == 1);
    assert(state == (expected == A640_PERF_OK ? A640_VERIFIED : A640_STARTED));
    if (mode == LATE) assert(m.delay == 5 && r.polls == 6);
    if (mode == NO_REPLY) assert(m.delay == 1000 && r.polls == 1000 && !m.cleared);
    if (mode == NACK) assert(r.verdict == 9);
    if (expected == A640_PERF_REJECTED || expected == A640_PERF_OK)
        assert(m.page[RX_R] == m.page[RX_W] && m.cleared == 1);
    else assert(m.page[RX_R] == 1020);
    assert(a640_send_first_perf(board, A640_VERIFIED, &state, rails, &owner, &r) == A640_PERF_PRECONDITION);
    assert(m.posted == 1);
}
struct regs_model {
    uint32_t gmu[0x5195];
    struct mock hfi;
    unsigned leases;
};
static bool healthy(void *ctx)
{
    ((struct regs_model *)ctx)->leases++;
    return true;
}
static void emulate_gmu(void *ctx, unsigned us)
{
    struct regs_model *m = ctx;
    assert(us == 100 && m->gmu[0x5194] == 1 && !m->gmu[0x5191]);
    assert(notify(&m->hfi));
    m->gmu[0x5192] |= 1;
}
static void test_mapped(const struct a640_board *board)
{
    static struct regs_model m;
    assert(a640_prepare_hfi_page(board, m.hfi.page, sizeof(m.hfi.page)));
    m.gmu[0x501c] = 0xbabeface;
    m.gmu[0x5180] = 1;
    m.gmu[0x5181] = 0x20000001;
    m.gmu[0x5192] = 0x80000000;  /* unrelated IRQ does not satisfy MSGQ */
    struct a640_perf_mapping map = { &m, m.gmu, sizeof(m.gmu)-1, m.hfi.page,
        sizeof(m.hfi.page), healthy, emulate_gmu };
    enum a640_attempt state = A640_NEW;
    struct a640_perf_result r;
    assert(a640_send_first_perf_mapped(board, A640_VERIFIED, &state, rails, &map, &r) == A640_PERF_PRECONDITION);
    assert(!m.leases);
    map.gmu_bytes++;
    assert(a640_send_first_perf_mapped(board, A640_VERIFIED, &state, rails, &map, &r) == A640_PERF_OK);
    assert(m.gmu[0x5191] == 1 && m.gmu[0x5192] == 0x80000001 && m.hfi.posted == 1);
    assert(r.polls == 2 && m.hfi.page[CMD_W] == 60 && m.hfi.page[RX_R] == 4);
}
int main(void)
{
    const struct a640_board *board = a640_choose_board("cepheus", 7, 0x153, 0x20002, 0x06040001);
    test_mapped(board);
    const enum a640_perf_status expect[] = {
        A640_PERF_OK, A640_PERF_OK, A640_PERF_PROTOCOL, A640_PERF_PROTOCOL, A640_PERF_PROTOCOL,
        A640_PERF_PROTOCOL, A640_PERF_PROTOCOL, A640_PERF_PROTOCOL, A640_PERF_REJECTED, A640_PERF_OK,
        A640_PERF_TIMEOUT, A640_PERF_PRECONDITION, A640_PERF_PRECONDITION, A640_PERF_IO,
        A640_PERF_IO, A640_PERF_IO, A640_PERF_IO,
    };
    _Static_assert(sizeof(expect)/sizeof(*expect) == LOST_LEASE + 1, "mode count");
    for (unsigned i = 0; i <= LOST_LEASE; i++) check(board, (enum reply)i, expect[i]);

    struct mock m = {0};
    struct a640_perf_owner owner = { &m, m.page, sizeof(m.page), sample, notify, clear, delay };
    struct a640_perf_result r;
    enum a640_attempt state = A640_NEW;
    assert(a640_prepare_hfi_page(board, m.page, sizeof(m.page)));
    assert(a640_send_first_perf(board, A640_STARTED, &state, rails, &owner, &r) == A640_PERF_PRECONDITION);
    assert(a640_send_first_perf(board, A640_VERIFIED, &state, NULL, &owner, &r) == A640_PERF_PRECONDITION);
    for (unsigned i = 0; i < 4; i++) {
        static const unsigned index[] = { CMD_W, RX_R, 7, 18 };
        unsigned at = index[i];
        uint32_t previous = m.page[at];
        m.page[at] = 1023;
        assert(a640_send_first_perf(board, A640_VERIFIED, &state, rails, &owner, &r) == A640_PERF_LAYOUT);
        m.page[at] = previous;
    }
    assert(!m.posted && !m.cleared && state == A640_NEW);
    puts("PASS HFI v2 PERF_TABLE: 59 words, ring padding/wrap, exact echoed request, ACK/NACK, timeout and no replay (host model)");
    return 0;
}
