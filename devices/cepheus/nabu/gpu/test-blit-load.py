#!/usr/bin/env python3
"""Check the real 64x16 blit stream, timestamps and stop paths on an in-memory CP model."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
base = (here.parents[1] / "a640/native-blit.h").read_text()
layout = base[base.index("enum {"):base.index("/* Call ONCE")]
commands = base[base.index("#define V640_BLIT_PARITY"):base.index("#undef V640_BLIT_BAND")]
source = r"""
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#define V640_ARRAY_COUNT(a) (sizeof(a)/sizeof((a)[0]))
enum { V640_KGSL_SMMU=0x02ca0000, V640_CP_SCRATCH=0x01200000, V640_CP_MARKER=0x600dc0de };
/* BLIT */
struct v640_smmu_report {
    unsigned cb_base;
    struct { unsigned phase, expected_fence, fence, marker, submitted, completed, rptr, wptr, status; } gpu_cp;
};
static struct v640_cp_memory { uint32_t ring[8192], scratch[1024]; } memory;
static struct v640_blit_pages blit;
static struct v640_smmu_report report;
static struct { void *va; } v640_cp_dma={&memory}, v640_blit_dma={&blit};
static struct { struct v640_smmu_report *report; unsigned cb, level, ready; } v640_dcvs={&report,9,3,0};
static unsigned v640_native_bw=1, v640_native_mode=7, v640_blit_verified=1;
static unsigned time_us, submits, fault;
enum { PIXEL=1, HEAT, STALE, STOP, STALL, STATUS, CLOCK, FAULT, PTR, FENCE, LATE };
static bool v640_dcvs_check(int32_t *t) {
    *t = (fault==HEAT && submits==3) || (fault==LATE && submits==8) ? 550 : 549;
    return fault!=STOP;
}
static bool v640_cp_sample(struct v640_smmu_report *r, unsigned cb, unsigned gmucb) {
    assert(cb==V640_KGSL_SMMU+0x8000 && gmucb==9 && r==&report);
    return fault!=FAULT || submits==0;
}
static void darwin_cache_flush(uintptr_t a, uintptr_t b) { assert(a < b); }
#define darwin_cache_invalidate darwin_cache_flush
static unsigned now_us(void) { return time_us; }
static void v640_rx_delay(unsigned us) { time_us += us; }
static bool v640_cp_submit(struct v640_smmu_report *r, struct v640_cp_memory *m, unsigned cb,
                            unsigned gmucb, unsigned start, const uint32_t *p, unsigned n) {
    assert(r==&report && m==&memory && cb==V640_KGSL_SMMU+0x8000 && gmucb==9);
    assert(n==120 && start==132+120*submits && start+n<8192);
    unsigned tag=(v640_dcvs.level<<8)|(1+submits%8);
    assert(p[0]==V640_BLIT_CMD(0x3eu,3) && p[1]==0x40080980 && p[2]==V640_CP_SCRATCH+0x400 && !p[3]);
    assert(p[112]==p[0] && p[113]==p[1] && p[114]==p[2]+8 && !p[115]);
    for(unsigned i=0;i<112;++i) {
        uint32_t expected=v640_blit_commands[i];
        if(i==101||i==106) expected^=tag;
        if(i==111) expected=0x424c0000|tag;
        assert(p[i+(i<108?4:8)]==expected);
    }
    for(unsigned y=0;y<16;++y)
        for(unsigned x=0;x<64;++x) {
            assert(blit.pixels[y][x]==(V640_BLIT_CANARY^tag));
            blit.pixels[y][x]=y<5?0xffff8000u:y<11?0xffffffffu:0xff0080ffu;
        }
    if(fault==PIXEL) blit.pixels[15][63]^=1;
    unsigned *s=m->scratch;
    assert(!s[48]&&!s[64]&&!s[80]&&!s[256]&&!s[257]&&!s[258]&&!s[259]);
    s[48]=p[105]; s[64]=p[110]^(fault==FENCE); s[80]=p[119]-(fault==STALE);
    s[256]=0xfffffff0; s[257]=submits+1; s[258]=16; s[259]=submits+2-(fault==CLOCK);
    r->gpu_cp.rptr=r->gpu_cp.wptr=r->gpu_cp.submitted=r->gpu_cp.completed=start+n;
    if(fault==PTR) --r->gpu_cp.rptr;
    r->gpu_cp.status=fault==STATUS?2:0;
    ++submits;
    return fault!=STALL;
}
#include "nabu-blit-load.h"
static void reset(void) {
    report=(struct v640_smmu_report){0x8000,{6,42,42,V640_CP_MARKER,132,132,132,132,0}};
    submits=time_us=0;
    v640_dcvs.level=3;
}
int main(void) {
    reset();
    assert(!v640_bw_blits(NULL,9,3) && !v640_bw_blits(&report,8,3) && !v640_bw_blits(&report,9,4));
    assert(!submits);
    for(unsigned row=3;row<=5;++row) {
        v640_dcvs.level=row;
        assert(v640_bw_blits(&report,9,row) && !v640_bw_blits(&report,9,row));
    }
    assert(report.gpu_cp.rptr==3012 && submits==24);
    for(fault=PIXEL;fault<=LATE;++fault) {
        reset();
        assert(!v640_bw_blits(&report,9,3));
        if(fault==HEAT) assert(submits==3);
        if(fault==STOP) assert(!submits);
        if(fault==LATE) assert(submits==8);
    }
}
"""
with tempfile.TemporaryDirectory() as folder:
    tmp = Path(folder)
    (tmp / "model.c").write_text(source.replace("/* BLIT */", layout + commands))
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                         "-I", here, "model.c", "-o", "model"], cwd=tmp, check=True)
    lines = subprocess.check_output(["./model"], cwd=tmp, text=True, timeout=10).splitlines()
    expected = [f"nabu-blit: row={row} batches=8 pixels=8192 wrong=0 ticks=256 "
                f"rptr={end} wptr={end} marker=0x424c0{row}08"
                for row, end in zip((3,4,5), (1092,2052,3012))]
    if lines != expected:
        raise SystemExit(lines)
    print("OK: 24 modeled blits, packet layout, 64-bit timing and 11 stop conditions")
