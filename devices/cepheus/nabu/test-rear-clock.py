#!/usr/bin/env python3
"""Exercise the actual camera OSM state machine against simulated Mi 9 counters."""
import runpy
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

PRE = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "cpufreq_hw.h"
#define MIN(a,b) ((a)<(b)?(a):(b))
#define PERIOD_MS 1000
#define NSEC_PER_MSEC 1000000ULL
#define say(...) ((void)0)
#define darwin_tl(...) ((void)0)
#ifndef __unused
#define __unused __attribute__((unused))
#endif
typedef uint64_t vm_offset_t;
typedef void *thread_call_param_t;
static uint64_t now = 1000000000, timer;
static bool stop, awake=true, osm_ui=true, osm_active=true;
static uint32_t ui_sleep, writes;
static int poke, ui_timer;
static uint64_t ui_guard, ui_begin;
static bool ui_raised;
static uint32_t rows[3], cycles[3], limit=156;
static int badlut, badcounter, badwrite;
static bool darwin_loader_stop_requested(void) { return stop; }
static bool darwin_backlight_awake(void) { return awake; }
static void thread_wakeup(int *p) {assert(p==&poke);}
static void thread_call_enter_delayed(int t, uint64_t when){timer=when;}
static uint64_t mach_absolute_time(void){return now;}
static void absolutetime_to_nanoseconds(uint64_t a,uint64_t *n){*n=a;}
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *a){*a=n;}
static bool gx_sample_ok(int t,unsigned silent,bool startup){return !silent && t>=0 && t<(startup?620:700);}
static bool ml_set_interrupts_enabled(bool on){return !on;}
'''

FAKE = r'''
static uint32_t rd(uint64_t addr) {
    unsigned d=addr>>16, off=addr&0xffff;
    assert(d==1 || d==2);
    switch(off){
    case 0: return 3;
    case 0xbc: return 0;
    case 0x920: return rows[d];
    case 0x9c0: return badcounter?0:cycles[d];
    case 0x704: return limit;
    default: assert(off>=0x110 && off<=0x390);
             return osm_profile[d-1][(off-0x110)/32] ^ badlut;
    }
}
static void wr(uint64_t addr, uint32_t value) {
    unsigned d=addr>>16;
    assert((d==1 || d==2) && (addr&0xffff)==0x920);
    assert(value==0 || value==(d==1?7:6));
    if (!badwrite || d!=2) rows[d]=value;
    ++writes;
}
'''

POST = r'''
static void advance(unsigned ms) {
    now+=ms*NSEC_PER_MSEC;
    for(int d=1;d<=2;d++) cycles[d]+=ms*(rows[d]?1497600:(d==1?710400:825600));
    if (timer && now>=timer) osm_ui_timeout(NULL,NULL);
}
static bool tick(int hot, unsigned silent) {
    if (osm_cam_tick(hot,silent)) return true;
    osm_ui_disable();
    return false;
}
int main(int argc,char **argv){
    int which=atoi(argv[1]);
    for (unsigned d=1;d<=2;d++){
        struct osm_reader *p=&osm_domains[d];
        p->base=d<<16; p->enable=3; p->slots=1; p->count=d==1?17:20;
        p->khz[osm_target[d-1]]=1497600;
    }
    darwin_thermal_camera(false);
    assert(tick(550,0) && !writes);
    darwin_thermal_camera(true);
    assert(tick(570,0) && !writes);
    advance(200);
    darwin_thermal_camera(true);
    if(which==8)badlut=1;
    if(which==9)badwrite=1;
    if(which==10)badcounter=1;
    if(which>=8 && which<=10){
        assert(!tick(570,0) && !rows[1] && !rows[2]);
        assert(writes==(which==9?3:0)); return 0;
    }
    assert(tick(570,0) && rows[1]==7 && rows[2]==6 && writes==2);
    advance(200); darwin_thermal_camera(true);
    assert(tick(590,0) && timer==now+600*NSEC_PER_MSEC);
    if (which >= 15) {
        cam_repeat=true;
        if(which==18 || which==19) {
            for(unsigned i=0;i<18000;i++){
                advance(200); darwin_thermal_camera(true);
                assert(tick(590,0) && timer==now+600*NSEC_PER_MSEC && writes==2);
            }
            if(which==19) {
                advance(601); darwin_thermal_camera(true);
                assert(!tick(590,0) && osm_cancel && !rows[1] && !rows[2]);
                return 0;
            }
        }
        if(which==16) {
            assert(tick(620,0) && !rows[1] && !rows[2] && cam_inhibited);
            advance(200); darwin_thermal_camera(true);
            assert(tick(550,0) && writes==4 && !rows[1]);
        }
        if(which==17) {
            advance(700); darwin_thermal_camera(false);
            assert(!tick(570,0) && osm_cancel && !rows[1]); return 0;
        }
        darwin_thermal_camera(false);
        assert(tick(550,0) && !cam_pulse && !rows[1] && !rows[2] && !ui_guard && !osm_cancel);
        advance(2000); osm_active=true; darwin_thermal_camera(true);
        assert(tick(550,0)); advance(200); darwin_thermal_camera(true);
        assert(tick(550,0) && rows[1]==7 && rows[2]==6 && writes==6);
        darwin_thermal_camera(false); assert(tick(550,0) && writes==8);
        return 0;
    }
    switch(which){
    case 0: darwin_thermal_camera(false); darwin_thermal_camera(true); assert(cam_pulse==1); break;
    case 1: advance(500); break;
    case 2: advance(600); assert(!rows[1] && !rows[2]); break;
    case 3: stop=true; break;
    case 4: awake=false; break;
    case 5: limit=155; break;
    case 6: case 7: break;
    case 11:
        while(now+200*NSEC_PER_MSEC<osm_finish) {
            advance(200); darwin_thermal_camera(true); assert(tick(590,0)); assert(timer<=osm_finish);
        }
        advance(200); assert(now==osm_finish); break;
    case 12: rows[2]=3; break;
    case 13: badcounter=1; advance(200); break;
    case 14: osm_active=false; break;
    }
    assert(!tick(which==6?620:590,which==7));
    assert(!rows[1] && rows[2]==(which==12?3:0));
    assert(osm_cancel && writes==(which==12?3:4));
}
'''


def section(s, start, end):
    return s[s.index(start):s.index(end, s.index(start))]


def main():
    mod = runpy.run_path(str(HERE / 'rear-clock.py'))
    board = Path(sys.argv[1]) / 'drivers/board'
    source = (board / 'thermal.c').read_text()
    cam = (board / 'camera.c').read_text()
    if 'osm_cam_tick(' not in source:
        source = mod['thermal'](source)
        cam = mod['camera'](cam)
    assert cam.count('darwin_thermal_camera(false);') == 5
    assert 'session_reader == proc_selfpid()' in cam
    c = '#include <stdlib.h>\n' + PRE
    c += section(source, 'struct osm_reader {', 'static bool osm_active;')
    c += section(source, 'static uint64_t osm_finish;', 'static bool\nosm_matches(') + FAKE
    c += section(source, 'static bool\nosm_matches(', 'static bool\nosm_safe_to_start(')
    c += section(source, 'static bool\nosm_fingerprint(', 'static bool\nosm_tick(')
    c += section(source, 'static void\nosm_ui_timeout(', 'static bool\nosm_ui_allowed(')
    c += section(source, 'static uint64_t\nosm_ui_ms(', 'static bool\nosm_ui_idle(')
    c += 'static uint32_t ui_source;\n' + section(source, 'static void\nosm_ui_disable(', '#else') + POST
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test'
        subprocess.run(['cc', '-std=c11', '-I', str(board), '-x', 'c', '-', '-o', str(exe)],
                       input=c, text=True, check=True)
        for i in range(20):
            subprocess.run([str(exe), str(i)], check=True)
    print('rear OSM clock: 20 host scenarios passed')


if __name__ == '__main__':
    main()
