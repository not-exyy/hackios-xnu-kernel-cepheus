#!/usr/bin/env python3
"""Exercise the actual instrumented FDT parser, EFI map and RX2 gate on a Mac."""
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
v = runpy.run_path(str(HERE / 'venus-loader.py'))
dtb = runpy.run_path(str(HERE / 'venus-platform.py'))['loader_dtb']()
DUET, RX2 = v['DUET'], v['RX2']

PRE = r'''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "Efi.h"
#define PAGE 4096ull
static uint64_t screen_told;
static int cepheus_zap_ready;
static int duet_probe(uint64_t a, uint32_t *p) { abort(); }
static void fail(const char *msg, uint64_t value) { fprintf(stderr, "%s\n",msg); abort(); }
'''

MAIN = r'''
int main(int argc, char **argv) {
	static uint8_t input[0x100000];
	assert(argc == 3);
	FILE *f = fopen(argv[1],"rb");
	assert(f && fread(input,1,sizeof(input),f) >= 40);
	fclose(f);
	duet_config.flags = DUET_CEPHEUS_GPU;
	duet_config.payload_base = 0xf0000000;
	duet_config.payload_max = 0x4000000;
	read_tree(input);
	for (unsigned i = 0; i < ram_count; i++) usable[usable_count++] = ram[i];
	for (unsigned i = 0; i < reserved_count; i++) subtract(reserved[i].base,reserved[i].end);
	uint8_t *base = (void *)(uintptr_t)0xa0000000;
	vp.verified = vp_verify(input,base,0x10000);
	if (!vp.verified && atoi(argv[2])) {
		fprintf(stderr,"unexpected denial invalid=%d fields=%llx nodes=%x\n",vp.invalid,
		    (unsigned long long)vp.fields,vp.nodes);
		abort();
	}
	assert(vp.verified == atoi(argv[2]));
	map_build(input,base,0x10000);
	assert(vp.published == vp.verified);
	if (!vp.verified) return 0;
	unsigned count = 0;
	for (unsigned i = 0; i < map_count; i++) {
		uint64_t b = map[i].physical_start;
		if (!vp_overlap(b,b + PAGE*map[i].pages)) continue;
		assert(b == VP_BASE && map[i].type == EfiReservedMemoryType && map[i].pages == 1280);
		assert(!map[i].virtual_start && !map[i].attribute);
		count++;
	}
	assert(count == 1);
	for (uint64_t pa = VP_BASE; pa < VP_END; pa += PAGE) assert(!page_attrs(pa,pa+PAGE));
	ram_count = 0;
	assert(!page_attrs(VP_BASE,VP_BASE+PAGE));
	initrd_base = VP_BASE - 4; initrd_end = VP_BASE + 4;
	assert(!vp_verify(input,base,0x10000)); initrd_base = initrd_end = 0;
	assert(!vp_verify(input,(void *)(uintptr_t)(VP_END-1),0x10000));
	usable[usable_count++] = (struct range){VP_END - PAGE, VP_END + PAGE};
	assert(!vp_verify(input,base,0x10000)); usable_count--;
	reserved[reserved_count++] = (struct range){VP_BASE, VP_END};
	assert(!vp_verify(input,base,0x10000)); reserved_count--;
	reserved[reserved_count++] = (struct range){VP_BASE - PAGE, VP_BASE + PAGE};
	assert(!vp_verify(input,base,0x10000)); reserved_count--;
	assert(vp_verify(input,base,0x10000));
	vp.stack[2] = VP_MEM;
	assert(!vp_property(2,"reusable",input,0));
	assert(!vp_property(2,"no-map",input,0));
	assert(!vp_property(2,"status",(void *)"disabled",9));
	vp.stack[2] = VP_NONE;
	uint8_t alias[] = {0,0,0,0x26,0,0,0x23,0x60,0,0,0,0};
	assert(!vp_property(2,"iommus",alias,12));
	assert(!vp_property(2,"memory-region",(void *)"\0\0\0\210",4));
	assert(!vp_property(2,"qcom,pas-id",(void *)"\0\0\0\11",4));
}
'''

RXPRE = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "efi.h"
static efi_system_table system_table, *ST = &system_table;
static efi_boot_services services, *BS = &services;
static struct { const char *name; } board = {"cepheus"}, *PLAT = &board;
static int str_eq(const char *a, const char *b) { return !strcmp(a,b); }
static efi_memory_descriptor d[2] = {{.phys_start=0x97600000,.pages=1280},{.phys_start=0x80000000,.pages=1}};
static int mode;
static efi_status EFIAPI get_map(uint64_t *size, void *map, uint64_t *key, uint64_t *stride, uint32_t *ver) {
	*size = sizeof(d); *ver = 1; *stride = mode == 7 ? 0 : sizeof(d[0]);
	memcpy(map,d,sizeof(d)); return mode == 8 ? (1ull << 63) : 0;
}
'''

RXMAIN = r'''
int main(int argc, char **argv) {
	mode = atoi(argv[1]);
	__typeof__(*ST->tables) tables[2] = {{VP_EFI_GUID,(void *)venus_loader_tag}};
	ST->tables = tables;
	ST->nr_tables = 1;
	BS->get_memory_map = get_map;
	uint8_t buf[4096];
	if (mode == 1) ST->nr_tables = 0;
	if (mode == 2) { tables[1] = tables[0]; ST->nr_tables++; }
	if (mode == 3) d[0].pages--;
	if (mode == 4) d[0].type = 7;
	if (mode == 5) d[0].attribute = 1;
	if (mode == 6) d[1] = d[0];
	if (mode == 9) d[1].pages = UINT64_MAX;
	if (mode == 10) d[0].virt_start = 0x97600000;
	if (mode == 11) d[1].phys_start = 0x97aff000;
	if (mode == 12) tables[0].table = buf, memset(buf,0,sizeof(buf));
	assert(venus_loader_claim(buf,sizeof(buf),mode == 13 ? 0x97500000 : 0xb0000000,0x10000000) == !mode);
	assert(!venus_loader_claim(buf,sizeof(buf),0xb0000000,0x10000000));
}
'''


def part(text, begin, end):
    return text[text.index(begin):text.index(end, text.index(begin))]


def run(*args):
    subprocess.run(args, check=True)


with tempfile.TemporaryDirectory() as work:
    temp = Path(work)
    o, r = temp / "duet", temp / "rx2"
    shutil.copytree(DUET, o)
    shutil.copytree(RX2, r)
    v['apply'](o, r)
    try:
        v['apply'](o, r)
    except ValueError:
        pass
    else:
        raise AssertionError("Reapplied loader edits")
    run('clang','-target','aarch64-none-elf','-ffreestanding','-fpie','-mstrict-align',
        '-O2','-Wall','-Werror','-c',o/'OpenDuet.c','-o',temp/'duet.o')
    run('clang','-target','arm64-windows-msvc','-ffreestanding','-I',RX2.parent/'boards',
        '-O2','-c',r/'loader.c','-o',temp/'rx2.obj')
    c = (o/'OpenDuet.c').read_text()
    parser = PRE + part(c,'struct duet_config {','extern struct duet_config') + '\nstruct duet_config duet_config;\n'
    parser += part(c,'static int bytes_same','/* --- what the bootloader')
    parser += part(c,'#define FDT_BEGIN_NODE','static void map_all(void)')
    parser += part(c,'#define MAX_DESCRIPTORS','/* --- the boot services')
    parser = parser.replace('static uint64_t page_attrs','''static int cepheus_zap_overlaps(uint64_t a, uint64_t b) {
        return a < CEPHEUS_ZAP_END && b > CEPHEUS_ZAP_BASE;
    }
    static uint64_t page_attrs''')
    parser = '#define CEPHEUS_ZAP_BASE 0x98f15000ull\n#define CEPHEUS_ZAP_END 0x98f17000ull\n' + parser
    (temp/'duet.c').write_text(parser + MAIN)
    rx = (r/'src/run.c').read_text()
    (temp/'rx.c').write_text(RXPRE + rx[:rx.index('/* Part of the loader')] + RXMAIN)
    for name, inc in (('duet',o),('rx',r)):
        run('clang','-I',inc,'-O1','-fsanitize=address,undefined','-fno-sanitize-recover=all',
            temp/(name+'.c'),'-o',temp/(name+'-test'))
    for i in range(14):
        run(temp/'rx-test',str(i))
    for target in (None,b'pil_video_region\0\0\0\0\0\0\0\3',b'venus_ns\0',b'venus_sec_non_pixel\0',
                   bytes.fromhex('00000000976000000000000000500000'),
                   bytes.fromhex('0100000024800000'), bytes.fromhex('25800000ba800000'),
                   bytes.fromhex('000000260000230000000060'), bytes.fromhex('000000260000230400000060')):
        data = bytearray(dtb)
        if target:
            assert data.count(target) == 1, target
            data[data.index(target)] ^= 1
        (temp/'test.dtb').write_bytes(data)
        run(temp/'duet-test',temp/'test.dtb','0' if target else '1')
print("Venus ABL DTB and RX2 EFI checks passed with two ARM64 object builds")
