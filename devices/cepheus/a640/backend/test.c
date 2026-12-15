/* SPDX-License-Identifier: APSL-2.0 */
#include "backend.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct memory {
    uint8_t tcm[2][0x4000], cache[2][0x3c000];
    unsigned writes, reads, copies;
    bool held, corrupt, reject_cache;
};
static bool held(void *ctx) { return ((struct memory *)ctx)->held; }
static bool tcm_write(void *ctx, enum a640_region reg, uint32_t off, uint32_t word)
{
    struct memory *m = ctx;
    assert((reg == A640_ITCM || reg == A640_DTCM) && off <= 0x3ffc && !(off & 3));
    memcpy(&m->tcm[reg == A640_DTCM][off], &word, 4);
    m->writes++;
    return true;
}
static bool tcm_read(void *ctx, enum a640_region reg, uint32_t off, uint32_t *word)
{
    struct memory *m = ctx;
    assert((reg == A640_ITCM || reg == A640_DTCM) && off <= 0x3ffc && !(off & 3));
    memcpy(word, &m->tcm[reg == A640_DTCM][off], 4);
    m->reads++;
    if (m->corrupt) *word ^= 1;
    return true;
}
static bool cache(void *ctx, enum a640_region reg, uint32_t off, const uint8_t *data, size_t bytes)
{
    struct memory *m = ctx;
    assert((reg == A640_ICACHE || reg == A640_DCACHE) && off <= 0x3c000 && bytes <= 0x3c000 - off);
    if (m->reject_cache) return false;
    memcpy(&m->cache[reg == A640_DCACHE][off], data, bytes);
    m->copies++;
    return true;
}
static void test_load(const struct a640_board *board, uint8_t *fw)
{
    static struct memory m;
    struct a640_load_owner ops = { &m, held, tcm_write, tcm_read, cache };
    enum a640_attempt attempt = A640_NEW;
    assert(!a640_load_stock_gmu(board, &attempt, &ops, fw, 37680));
    m.held = true;
    fw[200] ^= 1;
    assert(!a640_load_stock_gmu(board, &attempt, &ops, fw, 37680));
    fw[200] ^= 1;
    assert(!a640_load_stock_gmu(board, &attempt, &ops, fw, 37679));
    assert(attempt == A640_NEW && !m.writes && !m.copies);
    assert(a640_load_stock_gmu(board, &attempt, &ops, fw, 37680));
    assert(attempt == A640_VERIFIED && m.writes == 0x5560 / 4 && m.reads == m.writes && m.copies == 2);
    assert(!memcmp(m.tcm[0], fw + 16, 48));
    assert(!memcmp(m.cache[1] + 0x13000, fw + 37680 - 0x308, 0x308));
    assert(!a640_load_stock_gmu(board, &attempt, &ops, fw, 37680));
    m.corrupt = true;
    attempt = A640_NEW;
    assert(!a640_load_stock_gmu(board, &attempt, &ops, fw, 37680));
    assert(attempt == A640_STARTED && !a640_load_stock_gmu(board, &attempt, &ops, fw, 37680));
    attempt = A640_NEW;
    m.reject_cache = true;
    assert(!a640_load_stock_gmu(board, &attempt, &ops, fw, 37680) && attempt == A640_STARTED);
}
struct boot_test { bool ready, released, queues, timeout, unhealthy, stale, late_fault; };
static bool ready(void *ctx) { return ((struct boot_test *)ctx)->ready; }
static bool healthy(void *ctx)
{
    struct boot_test *b = ctx;
    return !b->unhealthy && !(b->late_fault && b->released);
}
static bool reg_read(void *ctx, uint32_t offset, uint32_t *value)
{
    struct boot_test *b = ctx;
    switch (offset) {
    case 0x14000: *value = !b->released; break;
    case 0x14070: *value = b->stale || (b->released && !b->timeout) ? 0xbabeface : 0; break;
    case 0x14600: *value = b->queues; break;
    case 0x14610: *value = 1; break;
    case 0x14614: *value = 0x60006000; break;
    default: abort();
    }
    return true;
}
static bool release(void *ctx) { struct boot_test *b = ctx; assert(!b->released); return b->released = true; }
static bool queues(void *ctx) { struct boot_test *b = ctx; assert(b->released && !b->queues); return b->queues = true; }
static void boot_delay(void *ctx, unsigned us) { (void)ctx; assert(us == 100); }
static void test_boot(const struct a640_board *board)
{
    struct boot_test b = { .ready = true, .stale = true };
    struct a640_gmu_start_owner o = { &b, ready, reg_read, release, queues, healthy, boot_delay };
    struct a640_boot_result r;
    enum a640_attempt attempt = A640_NEW;
    assert(!a640_start_gmu_hfi(board, A640_VERIFIED, &attempt, &o, &r) && !b.released);
    b.stale = false;
    assert(!a640_start_gmu_hfi(board, A640_STARTED, &attempt, &o, &r) && !b.released);
    assert(a640_start_gmu_hfi(board, A640_VERIFIED, &attempt, &o, &r) && r.fw_result == 0xbabeface && r.hfi_status == 1);
    assert(b.released && b.queues && attempt == A640_VERIFIED);
    b = (struct boot_test){ .ready = true, .timeout = true };
    attempt = A640_NEW;
    assert(!a640_start_gmu_hfi(board, A640_VERIFIED, &attempt, &o, &r) && r.fw_polls == 5000 && !b.queues);
    assert(!a640_start_gmu_hfi(board, A640_VERIFIED, &attempt, &o, &r) && attempt == A640_STARTED);
    b = (struct boot_test){ .ready = true, .late_fault = true };
    attempt = A640_NEW;
    assert(!a640_start_gmu_hfi(board, A640_VERIFIED, &attempt, &o, &r) && !b.queues && r.fw_polls == 1);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    const struct a640_board *board = a640_choose_board("cepheus", 8, 0x153, 0x20002, 0x06040001);
    assert(board && board->gpu == 0x02c00000 && board->gmu_chip == 0x06040100 && board->gmu_legacy);
    assert(a640_choose_board("cepheus", 7, 0x153, 0x20002, board->chip_id) == board);
    assert(!a640_choose_board("ceph", 4, 0x153, 0x20002, board->chip_id));
    assert(!a640_choose_board("cepheusX", 8, 0x153, 0x20002, board->chip_id));
    assert(!a640_choose_board("cepheus", 8, 0x153, 0x10002, board->chip_id));
    assert(!a640_choose_board("cepheus", 8, 0x153, 0x20002, 0x06030500));
    FILE *file = fopen(argv[1], "rb");
    static uint8_t fw[37680];
    assert(file && fread(fw, 1, sizeof(fw), file) == sizeof(fw) && getc(file) == EOF);
    fclose(file);
    static uint32_t page[4097];
    memset(page, 0xff, sizeof(page));
    assert(!a640_prepare_hfi_page(board, page, 4096));
    assert(!a640_prepare_hfi_page(board, (uint8_t *)page + 1, 16384));
    assert(!a640_prepare_hfi_page(NULL, page, 16384));
    assert(page[0] == UINT32_MAX && a640_prepare_hfi_page(board, page, 16384));
    assert(!page[0] && page[1] == 210 && page[2] == 6 && page[3] == 12 && page[4] == 3 && page[5] == 3);
    for (unsigned i = 0; i < 3; i++) {
        uint32_t *queue = page + 6 + 12 * i;
        assert(queue[0] == 1 && queue[1] == 0x60006350 + i * 0x1000 && queue[3] == 1024);
        assert(queue[2] == ((i < 2 ? 10u : 40u) << 8 | i) && !queue[10] && !queue[11]);
        assert(!queue[4] && !queue[5] && queue[6] == 1 && queue[7] == 1 && queue[8] == 1 && !queue[9]);
    }
    assert(!page[42] && !page[4095] && page[4096] == UINT32_MAX);
    test_load(board, fw);
    test_boot(board);
    puts("PASS board selection; legacy CM3 + HFI handshakes; HFI queue bytes; exact stock GMU, TCM readback and cache ranges (host model)");
}
