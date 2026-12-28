/* Compile against a staged native-stock.h. No device I/O. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "native-stock.h"

static bool v640_io_failed;
static uint32_t opt, status, gdscr, sp, reads, writes, trace[128][2];

static bool PE_parse_boot_argn(const char *arg, uint32_t *val, size_t len)
{
    assert(!strcmp(arg, "a640_nabu") && len == 4);
    *val = opt;
    return opt != 0;
}
static uint32_t v640_rx_read(uint32_t addr)
{
    ++reads;
    if (addr == 0x02c7e340) return status;
    if (addr == 0x02c9100c) return gdscr;
    assert(addr == 0x02c6a200);
    return sp;
}
static void v640_rx_write(uint32_t addr, uint32_t val)
{
    assert(writes < 128 && !(addr & 3));
    assert((addr >= 0x02c00000 && addr < 0x02c40000) ||
           (addr >= 0x02c68000 && addr < 0x02c90000));
    trace[writes][0] = addr;
    trace[writes++][1] = val;
}
#include "nabu-a640.h"
int main(void)
{
    uint32_t words[4] = {0, 0x18f, 0, 0};
    const uint8_t *fw = (const uint8_t *)words;
    assert(!v640_sqe_valid(NULL, 16, 12));
    assert(!v640_sqe_valid(fw, 15, 12));
    assert(!v640_sqe_valid(fw, 17, 16));
    assert(!v640_sqe_valid(fw, 16, 12));
    words[1] = 0x1a;
    assert(!v640_sqe_valid(fw, 16, 12));
    words[3] = 1;
    assert(v640_sqe_valid(fw, 16, 12));
    fw = (const uint8_t *)v640_cp_sqe;
    assert(!v640_sqe_valid(fw, sizeof(v640_cp_sqe), sizeof(v640_cp_sqe) - 5));
    assert(v640_sqe_valid(fw, sizeof(v640_cp_sqe), 8192*4));

    assert(v640_nabu_core(7));
    opt = 1;
    assert(v640_nabu_core(6));
    opt = 2;
    assert(v640_nabu_core(7));
    assert(!reads && !writes);
    opt = 1;
    assert(!v640_nabu_core(7));
    gdscr = UINT32_MAX;
    assert(!v640_nabu_core(7));
    gdscr = 0x80000000;
    status = 0x40;
    assert(!v640_nabu_core(7));
    status = 0;
    assert(!v640_nabu_core(7));
    sp = 0x105;
    v640_io_failed = true;
    assert(!v640_nabu_core(7));
    v640_io_failed = false;
    assert(!writes && v640_nabu_core(7));
    size_t n = sizeof(v640_hwcg)/sizeof(*v640_hwcg);
    size_t p = sizeof(v640_protect)/sizeof(*v640_protect);
    assert(n == 49 && p == 32 && writes == n + p + 7);
    assert(trace[3][0] == 0x02c6a200 && trace[3][1] == (sp & ~1u));
    assert(trace[4 + n][0] == 0x02c6a200 && trace[4 + n][1] == sp);
    assert(trace[5 + n][0] == 0x02c002b8 && trace[5 + n][1] == 0x8aa8aa82);
    assert(trace[6 + n][0] == 0x02c0213c && trace[6 + n][1] == 11);
    for (unsigned i = 0; i < p; i++) assert(trace[7 + n + i][0] == 0x02c02140 + i * 4);
    printf("A640 SQE %zu B, HWCG %zu, CP protection %zu, %u simulated writes OK\n",
           sizeof(v640_cp_sqe), n, p, writes);
}
