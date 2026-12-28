#!/usr/bin/env python3
"""Model A640 runtime batches with the real Darwin ring writer and cold BLIT payload."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
tree = Path(sys.argv[1]) if len(sys.argv) > 1 else here.parents[3] / "references/cepheus-darwin-nabu"
src = (tree / "drivers/board/adreno.c").read_text()
blit = (here.parents[1] / "a640/native-blit.h").read_text()
layout = blit[blit.index("enum {"):blit.index("/* Call ONCE")]
commands = blit[blit.index("#define V640_BLIT_PARITY"):blit.index("#undef V640_BLIT_BAND")]

s = r"""
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#define V640_ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))
enum { V640_KGSL_SMMU=0x02ca0000, V640_CP_SCRATCH=0x01200000 };
/* BLIT */
struct v640_smmu_report {
    unsigned cb_base;
    struct { unsigned rptr, wptr, status, cp_irq; } gpu_cp;
};
static struct v640_cp_memory { uint32_t ring[8192], scratch[1024]; } memory;
static struct v640_blit_pages blit;
static struct v640_smmu_report report;
static struct { void *va; } v640_cp_dma={&memory}, v640_blit_dma={&blit};
static struct { struct v640_smmu_report *report; unsigned cb; } v640_dcvs={&report,9};
static unsigned v640_native_bw=1, v640_native_mode=7, v640_blit_verified=1;
static unsigned time_us, submits, fault;
enum { STALL=1, MARKER, CLOCK, PIXEL, RPTR, STATUS, SAMPLE, IRQ, IO };
static bool a640_native_runtime_faulted, v640_io_failed, v640_bw_accepted=true, gpu_kept=true, a640_native_runtime_active=true;
static unsigned gpu_fence, gpu_timed;
static struct { uintptr_t memory; } core_ring={(uintptr_t)memory.ring}, core_scratch={(uintptr_t)memory.scratch};
static struct { uintptr_t base; } gpu;
#define CORE_RING_SIZE 32768
#define V640_CP_RING 0x01000000u
#define CORE_RING_ADDRESS 0x01000000u
#define CORE_SCRATCH_ADDRESS 0x01200000u
#define GPU_FENCE_AT 0x40
#define GPU_TIMES_AT 0x400
#define GPU_TIMES 64
#define CP_REG_TO_MEM 0x3e
#define CP_INDIRECT_BUFFER 0x3f
#define CP_MEM_WRITE 0x3d
#define CP_ALWAYS_ON_COUNTER 0x0980
#define CP_RB_WPTR 0x201c
static void darwin_cache_flush(uintptr_t a, uintptr_t b) { assert(a < b); }
#define darwin_cache_invalidate darwin_cache_flush
static unsigned now_us(void) { return time_us; }
static void v640_rx_delay(unsigned us) { time_us += us; }
static bool v640_cp_sample(struct v640_smmu_report *r, unsigned cb, unsigned gmucb) {
    assert(cb==V640_KGSL_SMMU+0x8000 && gmucb==9 && r==&report);
    return fault!=SAMPLE || !submits;
}
static unsigned cleaned;
static void to_memory(uintptr_t base, unsigned bytes) {
  assert(base>=core_ring.memory && base+bytes<=core_ring.memory+sizeof(memory.ring));
  cleaned+=bytes;
}
static void wr(uintptr_t reg, uint32_t val);
"""
s += src[src.index("#define RING_WORDS "):src.index("/* A register of the 3D core (by its word number)")]
s += src[src.index("/* What has been written to the ring since"):src.index("/* Let the 3D core have what is in the ring")]
s += r"""
#include "nabu-soak.h"
static void wr(uintptr_t reg, uint32_t val) {
  assert(reg==CP_RB_WPTR && val==ring_at && val==ring_sent && cleaned==1036*4);
  cleaned=0;
  unsigned i=report.gpu_cp.rptr, *s=memory.scratch;
  assert(i==report.gpu_cp.wptr && (i+1036)%8192==val);
  assert(!memcmp(s+512, v640_blit_commands, 448));
  for (unsigned j=0;j<259;j++,i=(i+4)%8192) {
    assert((i&3)==0 && i<=8188);
    const uint32_t *p=memory.ring+i;
    if (j==0||j==257) {
      assert(p[0]==V640_BLIT_CMD(0x3eu,3) && p[1]==0x40080980 && p[2]==0x01200200u+(j?8:0) && !p[3]);
    } else if (j==258) {
      assert(p[0]==V640_BLIT_CMD(0x3du,3) && p[1]==0x01200240u && !p[2] && p[3]);
      assert(s[144]==0);
      if(fault!=STALL) s[144]=p[3];
    } else {
      assert(p[0]==V640_BLIT_CMD(0x3fu,3) && p[1]==0x01200800u && !p[2] && p[3]==112);
    }
  }
  assert(!s[48]&&!s[64]&&!s[80]&&!s[128]&&!s[129]&&!s[130]&&!s[131]);
  s[48]=V640_BLIT_COLOR_DONE; s[64]=V640_BLIT_CACHE_DONE; s[80]=V640_BLIT_MARKER-(fault==MARKER);
  s[128]=0xfffffff0; s[129]=1; s[130]=16; s[131]=fault==CLOCK?1:2;
  for(unsigned y=0;y<16;++y)
    for(unsigned x=0;x<64;++x) {
      assert(blit.pixels[y][x]==V640_BLIT_CANARY);
      blit.pixels[y][x]=y<5?0xffff8000u:y<11?0xffffffffu:0xff0080ffu;
    }
  if(fault==PIXEL) blit.pixels[15][63]^=1;
  report.gpu_cp.rptr=report.gpu_cp.wptr=val;
  if(fault==RPTR) ++report.gpu_cp.rptr;
  if(fault==STATUS) report.gpu_cp.status=2;
  if(fault==IRQ) report.gpu_cp.cp_irq=1;
  if(fault==IO) v640_io_failed=true;
  ++submits;
}
static void reset(unsigned at) {
  report.cb_base=0x8000;
  ring_sent=ring_at=report.gpu_cp.rptr=report.gpu_cp.wptr=at;
  report.gpu_cp.status=report.gpu_cp.cp_irq=0;
  time_us=submits=0;
  v640_io_failed=false;
}
int main(void) {
  uint32_t ticks;
  reset(3012);
  memory.scratch[16]=0x1234;
  for(unsigned i=256;i<512;i++) memory.scratch[i]=i;
  for(unsigned i=0;i<2048;i++) {
    assert(v640_soak_batch(&ticks) && ticks==32);
    assert(ring_at==(3012+(i+1)*1036)%8192);
  }
  assert(memory.scratch[16]==0x1234);
  for(unsigned i=256;i<512;i++) assert(memory.scratch[i]==i);
  assert(ring_at==3012 && submits==2048);
  for(fault=STALL;fault<=IO;++fault){
     reset(8188);
     assert(!v640_soak_batch(&ticks) && !ticks && submits==1);
  }
  reset(33); assert(!v640_soak_batch(&ticks) && !submits);
  reset(32); gpu_fence=1; assert(!v640_soak_batch(&ticks) && !submits);
  puts("PASS 2048 positions / 524288 IB calls / wrap, fence, timestamps and 9 injected faults");
}
"""
s = s.replace("/* BLIT */", layout + commands)
cc = shlex.split(os.environ.get("CC", "cc"))
with tempfile.TemporaryDirectory() as work:
    model = Path(work) / "soak"
    subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                         "-I", here, "-x", "c", "-", "-o", model], input=s, text=True, check=True)
    subprocess.run([model], cwd=work, timeout=15, check=True)
