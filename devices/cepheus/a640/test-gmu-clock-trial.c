/* Host model of the kernel transaction, including the outer CX acquire/release. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
#define PAGE_MASK 0x3ffful
#define VM_WIMG_IO 0
#define CBCR_ENABLE 1u
#define CBCR_OFF (1u << 31)
#define round_page(x) (((x) + PAGE_MASK) & ~PAGE_MASK)
#define CFG 0x171004ul
#define BASE 0x02c90000ul
#define ROOT (BASE+0x1120)

static uint32_t state[0x2000/4], write_value[8];
static vm_offset_t write_addr[8];
static unsigned writes, maps, unmaps;
static bool force_stuck, off_stuck;
static uint32_t *word(vm_offset_t addr) {
	assert(addr>=BASE && addr<BASE+sizeof(state) && !(addr&3));
	return &state[(addr-BASE)/4];
}
static uint32_t rd(vm_offset_t addr) {
	if (addr == CFG) return 1;
	return *word(addr);
}
static void wr(vm_offset_t addr, uint32_t v) {
	assert(writes<8);
	write_addr[writes]=addr;
	write_value[writes++]=v;
	assert(addr==BASE+0x106c || addr==ROOT);
	if (addr==ROOT) {
		bool on=v&2;
		*word(addr)=(v&~CBCR_OFF) | ((on ? force_stuck : !off_stuck) ? CBCR_OFF : 0);
	} else {
		bool collapse=v&1;
		*word(addr)=collapse ? 0x00222001 : 0xf8222000;
		*word(BASE+0x1540)=collapse ? 0x5ff4 : 0x80001fe0;
	}
}
static void spin_us(unsigned us) { assert(us<=100); }
static vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t bytes,unsigned attr) {
	assert(pa==BASE && bytes==0x4000 && attr==0); maps++; return pa;
}
static void ml_io_unmap(vm_offset_t pa, vm_size_t size) {
	assert(pa==BASE && size==0x4000); unmaps++;
}
static char logs[4096];
#include <stdarg.h>
static int log_msg(const char *fmt,...) {
	va_list va; va_start(va,fmt); size_t at=strlen(logs); assert(at<sizeof(logs));
	int n=vsnprintf(logs+at,sizeof(logs)-at,fmt,va); va_end(va); return n;
}
#define printf log_msg
#include "../../../drivers/board/adreno640_cx_trial.h"
#undef printf

static void reset(void) {
	memset(state,0,sizeof(state)); logs[0]=0; writes=maps=unmaps=0; force_stuck=off_stuck=false;
	*word(BASE+0x106c)=0x00222001; *word(BASE+0x1540)=0x5ff4;
	*word(ROOT)=CBCR_OFF; *word(BASE+0x1098)=0x80004220; *word(BASE+0x1064)=CBCR_OFF;
	*word(BASE+0x109c)=1;
}
static void check_four(void) {
	assert(writes==4 && maps==1 && unmaps==1);
	assert(write_addr[0]==BASE+0x106c && write_addr[1]==ROOT && write_addr[2]==ROOT && write_addr[3]==BASE+0x106c);
	assert(write_value[0]==0x222000 && write_value[1]==(CBCR_OFF|2) && !(write_value[2]&2) && write_value[3]==0xf8222001);
	assert(strstr(logs,"CX trial: on=1 restored=1"));
}
int main(void) {
	reset(); adreno640_cx_trial(CFG,true); check_four(); assert(strstr(logs,"GMU root on=1 restored=1"));
	reset(); force_stuck=true; adreno640_cx_trial(CFG,true); check_four(); assert(strstr(logs,"GMU root on=0 restored=1"));
	reset(); off_stuck=true; adreno640_cx_trial(CFG,true); check_four(); assert(strstr(logs,"GMU root on=1 restored=0"));
	const unsigned offsets[]={0x1120,0x1124,0x1098,0x1064};
	const uint32_t values[]={0x80000002,0x602,1,0xa0000000};
	for (unsigned i=0;i<4;i++) {
		reset(); *word(BASE+offsets[i])=values[i]; adreno640_cx_trial(CFG,true);
		assert(writes==2 && strstr(logs,"GMU root skipped") && strstr(logs,"CX trial: on=1 restored=1"));
	}
	reset(); adreno640_cx_trial(CFG,false); assert(writes==2 && !strstr(logs,"GMU root"));
	puts("PASS: isolated clock pulse, both timeouts, inherited/unstable conditions, outer CX rollback and CX-only compatibility");
}
