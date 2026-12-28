/* SPDX-License-Identifier: APSL-2.0
 * Two-target adaptation of shimoku74/arm64-opencore's arch/arm64/boot/src/picker.c.
 * Run before OpenDuet turns on the MMU so Android keeps its original ABL handoff. */
#include <stdint.h>
#include <stddef.h>

#define HZ 19200000ull
#define FB_PIXELS (1080u*2340u)
#define MI9_FB ((volatile uint32_t *)(uintptr_t)0x9c000000)
extern __attribute__((visibility("hidden"))) const uint32_t artwork[], artwork_end[];

static uint64_t ticks(void)
{
    uint64_t r;
    __asm__ volatile ("isb; mrs %0,cntvct_el0" : "=r"(r) :: "memory");
    return r;
}
#include "mi9-uefi-keys.h"
#include "mi9-uefi-fdt.h"
#include "mi9-art.h"

/* The firmware left a single active 1080x2340 surface. Do not repoint
 * the scanout or assume that the rest of the splash reservation is free.
 * Pre-MMU: use aligned integer pairs; no FP/SIMD or cache-mode changes. */
static inline void fill(volatile uint32_t *dst, unsigned pixels)
{
    uint64_t black=0xff000000ff000000ull;
    while (pixels>=16) {
        __asm__ volatile ("stp %1,%1,[%0]\n"
                          "stp %1,%1,[%0,#16]\n"
                          "stp %1,%1,[%0,#32]\n"
                          "stp %1,%1,[%0,#48]" :: "r"(dst),"r"(black) : "memory");
        pixels-=16; dst+=16;
    }
    for (;pixels;pixels-=4,dst+=4)
        __asm__ volatile ("stp %1,%1,[%0]" :: "r"(dst),"r"(black) : "memory");
}
static inline void line(volatile uint32_t *dst,const uint32_t *src,unsigned pixels)
{
    while (pixels>=16) {
        __asm__ volatile ("ldp x4,x5,[%1]\n"
                          "ldp x6,x7,[%1,#16]\n"
                          "ldp x8,x9,[%1,#32]\n"
                          "ldp x10,x11,[%1,#48]\n"
                          "stp x4,x5,[%0]\n"
                          "stp x6,x7,[%0,#16]\n"
                          "stp x8,x9,[%0,#32]\n"
                          "stp x10,x11,[%0,#48]" :: "r"(dst),"r"(src)
                          : "x4","x5","x6","x7","x8","x9","x10","x11","memory");
        pixels-=16; dst+=16; src+=16;
    }
    for (;pixels;pixels-=4,dst+=4,src+=4)
        __asm__ volatile ("ldp x4,x5,[%1]\n"
                          "stp x4,x5,[%0]" :: "r"(dst),"r"(src) : "x4","x5","memory");
}
/* Visit all lines in a dispersed order instead of wiping from top to bottom
 * on slow uncached memory. Each step is coprime to its region's height. */
static inline unsigned advance(unsigned y,unsigned step,unsigned height)
{
    y+=step;
    return y>=height ? y-height : y;
}
static void draw(unsigned focus,unsigned old)
{
    int first=old==4;
    if (first) {
        for (unsigned i=0,y=0;i<2340;i++,y=advance(y,893,2340))
            fill(MI9_FB+y*1080,1080);
    }
    unsigned changed=first ? 15u : ((1u<<focus)|(1u<<old));
    const uint32_t *left=artwork+(focus==0?ACTIVE0:IDLE0);
    const uint32_t *right=artwork+(focus==1?ACTIVE1:IDLE1);
    /* Interleave left and right so neither disk has to wait for the other. */
    if (changed&3) {
        for (unsigned i=0,y=0;i<288;i++,y=advance(y,109,288)) {
            volatile uint32_t *row=MI9_FB+(1005+y)*1080;
            if (changed&1) line(row+238,left+292*y,292);
            if (changed&2) line(row+552,right+292*y,292);
        }
        if (first) for (unsigned y=0;y<20;y++) {
            volatile uint32_t *row=MI9_FB+(1308+y)*1080;
            line(row+326,artwork+CAPTION0+112*y,112);
            line(row+640,artwork+CAPTION1+112*y,112);
        }
        for (unsigned y=0;y<84;y++) {
            volatile uint32_t *row=MI9_FB+(1336+y)*1080+342;
            if (old<2) fill(row+314*old,84);
            if (focus<2) line(row+314*focus,artwork+POINTER0+84*y,84);
        }
    }
    if (changed&12) for (unsigned y=0;y<96;y++) {
        volatile uint32_t *row=MI9_FB+(2166+y)*1080;
        if (changed&4) line(row+406,artwork+(focus==2?PRESSED0:NORMAL0)+96*y,96);
        if (changed&8) line(row+578,artwork+(focus==3?PRESSED1:NORMAL1)+96*y,96);
    }
    __asm__ volatile ("dsb sy" ::: "memory");
}
/* Same PSCI interface as OpenDuet. A rejected request falls back to Android. */
static void system_action(unsigned focus)
{
    register uint64_t fn __asm__("x0")=focus==2 ? 0x84000009u : 0x84000008u;
    __asm__ volatile("mov x1,xzr; mov x2,xzr; mov x3,xzr; smc #0"
                     : "+r"(fn) : : "x1","x2","x3","x4","x5","x6","x7","x8","x9",
                       "x10","x11","x12","x13","x14","x15","x16","x17","memory","cc");
}
/* 20 ms samples. Abort on a broken timer, a failed read or ambiguous power chord. */
static int pause_sample(void)
{
    uint64_t prev=ticks(),start=prev;
    unsigned stalled=0;
    for (;;) {
        uint64_t now=ticks();
        if (now<prev || now-start>HZ/4) return 0;
        if (now-start>=HZ/50) return 1;
        stalled=now==prev ? stalled+1 : 0;
        if (stalled>4096) return 0;
        prev=now;
    }
}
int mi9_menu(const void *tree)
{
    uint64_t freq;
    __asm__ volatile ("mrs %0,cntfrq_el0" : "=r"(freq));
    if (freq!=HZ || !mi9_tree_ok(tree) || !mi9_keys_open()) return 0;
    int first=mi9_keys_read();
    if (first<0 || (uintptr_t)artwork_end-(uintptr_t)artwork!=ART_WORDS*4) return 0;
    draw(0,4);
    /* Accept a volume press during the first paint if it was released at
     * entry. Power still needs two released samples after painting. */
    unsigned armed=(~(unsigned)first)&6u, down=(unsigned)first,last=down,chosen=0;
    uint64_t start=ticks();
    unsigned touched=0,confirm=0;
    for (unsigned poll=0;poll<1200;poll++) {
        if (!pause_sample()) return 0;
        int value=mi9_keys_read();
        if (value<0) return 0;
        unsigned held=(unsigned)value;
        unsigned steady=~(last^held), now=(down&~steady)|(held&steady);
        unsigned pressed=now&~down&armed;
        armed|=~held&~last;
        last=held; down=now;
        if ((ticks()-start)/HZ >= (touched ? 24u : 8u)) break;
        if ((held|now)&6) confirm=0;
        if (pressed==1 && now==1 && held==1) {
            if (chosen<2) return (int)chosen;
            confirm=1; /* Require a clean release before a power operation. */
        }
        if (confirm && !now && !held) {
            system_action(chosen);
            break;
        }
        if ((pressed==2 || pressed==4) && now==pressed && held==pressed) {
            /* Vol- advances Android -> iOS -> restart -> off.
             * Vol+ traverses the same ring backwards. */
            unsigned previous=chosen;
            chosen=(chosen+(pressed==4 ? 1u : 3u))%4;
            draw(chosen,previous);
            touched=1;
        }
    }
    if (chosen) draw(0,chosen);
    return 0;
}
