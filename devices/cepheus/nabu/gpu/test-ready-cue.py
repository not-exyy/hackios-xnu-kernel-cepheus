#!/usr/bin/env python3
"""Exercise the actual display cue in both trees, without a phone."""
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
PRE = r"""
#include <cassert>
#include <cstdint>
#include <vector>
static unsigned gCuePhysical=1, gCueBench=1, gCueTrace=512, gTouchLat=1;
static uint64_t darwin_bench_cue, darwin_bench_fifo_after, clock_us=2000000;
static uint64_t micros(uint64_t a) { return a; }
static uint64_t mach_absolute_time() { return clock_us; }
static bool window=true;
static bool scanWaitRows(int a,int b,uint64_t t) {assert(a==930 && b==1026 && t); return window;}
static bool scanInTime(int a,uint64_t t) {assert(a==930 && t); return true;}
#define darwin_tl(...) ((void)0)
static struct { uint64_t v_physaddr; } vinfo={0x9c000000};
static struct { bool cepheus; } gPanel={true};
struct IOMobileFramebuffer {
    unsigned fPanelWidth=1080, fPanelHeight=2340, fRowBytes=4320;
    bool fGraphics=true;
    unsigned fFlipCount=0, fCueKey=0, fCueState=0, targets=0;
    uint8_t *fBase=nullptr;
    uint64_t fScanTarget=1;
    uint64_t cepheusScanTarget(){return ++targets;}
    void drawThermalCue(bool idle);
};
"""
POST = r"""
int main() {
    IOMobileFramebuffer fb;
    std::vector<uint32_t> px(1080*2340, 0x11223344);
    fb.fBase=reinterpret_cast<uint8_t *>(px.data());
    auto sample=[](unsigned state,unsigned t){darwin_bench_cue=(clock_us<<12)|(state<<10)|t;};
    sample(1,530);
    gCueTrace=96; fb.drawThermalCue(true); assert(!fb.fCueKey);
    gCueTrace=512; gCuePhysical=0; fb.drawThermalCue(true); assert(!fb.fCueKey);
    gCuePhysical=1; fb.fFlipCount=1; fb.drawThermalCue(true); assert(!fb.fCueKey);
    fb.fFlipCount=0; fb.fRowBytes=4316; fb.drawThermalCue(true); assert(!fb.fCueKey);
    fb.fRowBytes=4320; window=false; fb.drawThermalCue(true); assert(!fb.fCueKey);
    window=true;
    auto expect=[&](unsigned state,unsigned color){
        fb.drawThermalCue(true);
        assert(fb.fCueState==state+1 && px[978*1080+300]==color);
    };
    expect(0,0xffffc149);
    darwin_bench_fifo_after=clock_us+1; expect(0,0xffffc149);
    ++clock_us; expect(1,0xff44f8a7);
    auto n=fb.targets; expect(1,0xff44f8a7); assert(fb.targets==n);
    px[978*1080+300]=0; fb.drawThermalCue(false); expect(1,0xff44f8a7);
    clock_us+=500001; expect(0,0xffffc149);
    sample(1,550); expect(0,0xffffc149);
    sample(2,528); expect(2,0xff76cafe);
    for(unsigned y=0;y<2340;y++)
        for(unsigned x=0;x<1080;x++)
            if(y<930 || y>=1026 || x<276 || x>=804)
                assert(px[y*1080+x]==0x11223344);
    return 0;
}
"""

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "cue.cpp"
    for tree in ("references/cepheus-darwin-nabu", "."):
        text = (ROOT / tree / "drivers/iokit/MiniIOMobileFramebuffer.cpp").read_text()
        body = text[text.index("static bool\ncueEnabled("):text.index("void\nIOMobileFramebuffer::presenter(void)")]
        src.write_text(PRE + body.replace("hakios_", "darwin_") + POST)
        binary = src.with_suffix("")
        subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                        "-fsanitize=address,undefined", str(src), "-o", str(binary)], check=True)
        subprocess.run([binary], check=True)
        print(tree, "thermal cue, stale samples, profile, timing and panel bounds passed")

