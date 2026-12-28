#!/usr/bin/env python3
"""Model the actual resident OpenDuet and RX2 code. No device or archive required."""
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PRE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "Efi.h"
#define DUET_CEPHEUS_GPU 2
static struct { int flags; } duet_config = {2};
static uint64_t ufs_hc = 0x01d84000;
static int scenario, writes, flushes, gpt_bad, reads[2];
static uint8_t testbuf[4<<20], bounce[4<<20], disk[2][(4<<20)+8192];
static void say(const char *msg, uint64_t arg) {}
'''

# Actual EFI discovery/partition operations, down through the CDB gate.
# Replace only the physical UFS transport with a sparse two-slot memory model.
TRANSPORT = r'''
	uint64_t lba = be32(cdb + 2);
	assert(lun == 0);
	if (dir == UFS_NONE) {
		assert(cdb[0] == 0x35 && !data && !bytes);
		flushes++;
		return scenario == 22 ? EFI_DEVICE_ERROR : 0;
	}
	uint64_t at[] = {1, 2, VA_LAST, VA_END+1};
	for (int i = 0; i < 4; i++) if (lba == at[i]) {
		assert(bytes == 4096 && dir == UFS_IN);
		memcpy(data, va_gpt[i], 4096);
		if (gpt_bad == i+1) ((uint8_t *)data)[123] ^= 1;
		return EFI_SUCCESS;
	}
	uint64_t rel = lba - VA_DARWIN - 2097152;
	unsigned i = rel / VA_SLOT_LEN;
	uint64_t start = (rel % VA_SLOT_LEN) * 4096;
	assert(i < 2 && start + bytes <= sizeof(disk[i]));
	if (dir == UFS_IN) {
		if (start) {
			reads[i]++;
			if (scenario == 16 && i == 1) return EFI_DEVICE_ERROR;
			if (scenario == 18 && i == 1) disk[0][31] ^= 1;
		}
		memcpy(data, disk[i] + start, bytes);
		if (scenario == 23 && writes) ((uint8_t *)data)[0] ^= 1;
		return EFI_SUCCESS;
	}
	assert(cdb[0] == 0x2a && cdb[1] == 8 && dir == UFS_OUT);
	assert(lba >= VA_DARWIN + VA_FIRST && lba + bytes/4096 <= VA_DARWIN + VA_LIMIT);
	writes++;
	if (scenario == 21) return EFI_DEVICE_ERROR;
	memcpy(disk[i] + start, data, bytes);
	return EFI_SUCCESS;
}
'''

RX2 = r'''
#include "src/block_page.h"
static const struct { struct { uint64_t write_first, write_end; } own; } board = {{2097152, 3145728}}, *PLAT = &board;
static int hc_refused_reads;
#define hc_list_is_uefis() 1
#define BLOCK_BUFFER_SIZE sizeof(testbuf)
#define block_buffer testbuf
#define EFI_ERROR(s) (((s) >> 63) != 0)
#define dsu_read(...) EFI_DEVICE_ERROR
#define print(...) ((void)0)
#define READ_SYSREG(x) 1
#define clean_dcache(...) ((void)0)
#define flush_dcache(...) ((void)0)
'''

MAIN = r'''
static void header(uint8_t *p, unsigned i, uint64_t gen, uint64_t n, uint32_t crc) {
	uint32_t version = 1;
	uint64_t entries = 1;
	memset(p, 0, 4096);
	memcpy(p, "RDWVAR", 6);
	memcpy(p+8, &version, 4);
	memcpy(p+12, &i, 4);
	memcpy(p+16, &gen, 8);
	memcpy(p+24, &n, 8);
	memcpy(p+32, &entries, 8);
	memcpy(p+48, &crc, 4);
	crc = crc32_of(p, 56);
	memcpy(p+52, &crc, 4);
}

static int request(uint64_t lba) {
	block_shared.ask.count = 1;
	block_shared.ask.op = BLOCK_OP_WRITE;
	block_shared.ask.lba = lba;
	block_shared.ask.request++;
	block_poll();
	return !block_shared.answer.status;
}

int main(int argc, char **argv) {
	assert(argc == 2);
	scenario = atoi(argv[1]);
	unsigned target = (scenario == 1 || scenario == 3);
	uint64_t len = 56 + (scenario == 24 ? (4<<20) : 0);
	for (int i = 0; i < 2; i++) {
		memset(disk[i]+4096, i ? 0x93 : 0x26, len);
		uint32_t crc = crc32_of(disk[i]+4096, len);
		header(disk[i], i, i == target ? 262 : 263, len, crc);
		disk[i][4096+len] = 0xfe; /* padding is not part of the archive CRC */
	}
	if (scenario == 2 || scenario == 3) memset(disk[target], 0, 4096);
	if (scenario == 4 || scenario == 5) disk[scenario-4][4096+20] ^= 1;
	if (scenario == 6 || scenario == 7) disk[scenario-6][52] ^= 1;
	if (scenario == 8 || scenario == 9) disk[scenario-8][87] ^= 1;
	if (scenario == 10) header(disk[0], 0, 263, len, crc32_of(disk[0]+4096, len));
	if (scenario == 11) memset(disk, 0, sizeof(disk));
	if (scenario == 12) header(disk[0], 0, UINT64_MAX, len, crc32_of(disk[0]+4096, len));
	if (scenario == 13) header(disk[1], 0, 264, len, crc32_of(disk[1]+4096, len));
	if (scenario == 14) header(disk[0], 0, 264, 1ULL<<31, 0);
	if (scenario == 15) header(disk[0], 0, 0, len, crc32_of(disk[0]+4096, len));
	if (scenario == 17) gpt_bad = 4;
	if (scenario == 25) memset(disk[0], 0, 56), disk[0][58] = 1;
	ufs_bounce = bounce;
	struct ufs_unit *u = &ufs_units[0];
	u->media.block_size = VA_BLOCK;
	u->media.last_block = VA_LAST;
	u->media.read_only = 1;
	u->media.media_id = 1;
	u->bio.media = &u->media;
	u->bio.write_blocks = ufs_write_blocks;
	ufs_partitions(u);
	va_prepare();
	if ((scenario >= 4 && scenario <= 18) || scenario == 25) {
		assert(!va_part && va_state == VA_LOCKED && !writes);
		for (unsigned i = 0; i < ufs_part_count; i++) assert(ufs_parts[i].media.read_only);
		return 0;
	}
	assert(va_part && va_state == VA_EMPTY_HEADER && va_slot == target && va_next == 264);
	assert(reads[1-target] && (scenario == 2 || scenario == 3 || reads[target]));
	if (scenario == 24) assert(reads[0] == 2 && reads[1] == 2);
	for (unsigned i = 0; i < ufs_part_count; i++) if (&ufs_parts[i] != va_part)
		assert(ufs_parts[i].media.read_only);
	assert(u->bio.write_blocks(&u->bio, 1, VA_DARWIN+VA_FIRST, 4096, testbuf) == EFI_WRITE_PROTECTED);
	block_shared.parts = 1;
	block_shared.part[0].blocks = VA_END - VA_DARWIN + 1;
	block_shared.part[0].block_size = VA_BLOCK;
	block_keep_last();
	block_bios[0] = &va_part->bio;
	char args[] = "ufs_write=1 gallery=1 foo";
	block_write_requested = block_enabled = 1;
	assert(!rg_bind(args, strlen(args)));
	block_write_part = 0;
	rg_selected = rg_pick(block_bios[0]);
	assert(rg_selected == target + 1);
	assert(rg_bind(args, strlen(args)) && args[20] == '1' + target);
	char twice[] = "gallery=1 gallery=2";
	assert(!rg_bind(twice, strlen(twice)) && !rg_bind(args, 20));
	assert(!rg_permits(VA_LIMIT-1, 2) && !rg_permits(VA_FIRST, UINT64_MAX));
	assert(!request(VA_FIRST-1) && !request(VA_LIMIT) && !request(UINT64_MAX) && !writes);
	memset(testbuf, 0, 4096);
	if (scenario == 19) gpt_bad = 3;
	if (scenario == 20) disk[1][10] ^= 1;
	int ok = request(VA_FIRST);
	if (scenario >= 19 && scenario <= 23) {
		assert(!ok && !rg_selected && block_write_part == -1);
		int before = writes;
		assert(!request(VA_FIRST+1) && writes == before);
		if (scenario < 21) assert(!writes && va_state == VA_LOCKED);
		return 0;
	}
	assert(ok && writes == 1 && flushes == 1);
	memset(testbuf, 0x66, 4096);
	assert(request(VA_FIRST+1));
	uint32_t crc = crc32_of(testbuf, 56);
	header(testbuf, target, 265, 56, crc);
	assert(va_part->bio.write_blocks(&va_part->bio, 1, VA_FIRST, 4096, testbuf) == EFI_WRITE_PROTECTED);
	header(testbuf, target, 264, 56, crc);
	assert(request(VA_FIRST));
	assert(writes == 3 && flushes == 3 && va_state == VA_LOCKED);
	assert(rg_pick(&va_part->bio) == 2 - target); /* next cold boot changes sides */
	va_prepare();
	assert(!request(VA_FIRST) && writes == 3 && va_state == VA_LOCKED);
	return 0;
}
'''


def section(source, first, last):
    at = source.index(first)
    return source[at:source.index(last, at)]


def test(tmp):
    od, rx = tmp / 'OpenDuet', tmp / 'rx2'
    shutil.copytree(base['DUET'], od)
    shutil.copytree(base['RX2'], rx)
    base['apply'](od, rx)
    resident['apply'](od, rx)
    source = (od / 'OpenDuet.c').read_text()
    service = (rx / 'src/ufs_service.c').read_text()
    run = (rx / 'src/run.c').read_text()
    assert run.index('block_start();') < run.index('rg_bind(ba->commandLine, n)') < run.index('print("cmdline:')
    block = (rx / 'src/ufs_block.c').read_text().split('/* the bytes of a device path')[0]
    block = block.replace('aligned(0x2000)', 'aligned(0x1000)')
    survey = (rx / 'src/ufs_survey.c').read_text()
    poll = service[service.index('static void\nblock_poll(void)'):]
    poll = poll.replace('__asm__ volatile ("dmb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    code = (PRE + section(source, 'static int bytes_same', 'static size_t cstrlen') +
            section(source, 'static uint32_t be32', 'static uint64_t cells') +
            section(source, '#define UFS_IS ', 'static uint32_t ufs_rd') +
            section(source, '#include "venus-archive-bindings.h"', '	if (ufs_list == NULL || ufs_dead') +
            TRANSPORT + section(source, 'static void ufs_cdb10', 'static void ufs_start(void)') +
            section(source, 'static uint32_t le32(const uint8_t *p)\n{', '/* a PE32+') +
            RX2 + block + section(survey, 'static uint32_t\nufs_crc32', "/*\n * A unit's GPT checks itself") +
            section(service, '/* Compiled independently', 'static void\nblock_start(void)') + poll + MAIN)
    (tmp / 'test.c').write_text(code)
    subprocess.run(['clang', '-I', od, '-I', rx, '-O1', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', tmp / 'test.c', '-o', tmp / 'test'], check=True)
    for scenario in range(26):
        subprocess.run([tmp / 'test', str(scenario)], check=True)
    print('26 resident OpenDuet/RX2 scenarios passed, including both slots, CRC, GPT, command line and I/O faults')


if __name__ == '__main__':
    with runpy.run_path(str(HERE.parent / 'test-ufs-var.py'))['synthetic_profile'](), tempfile.TemporaryDirectory() as work:
        resident = runpy.run_path(str(HERE / 'resident-gallery.py'))
        base = resident['BASE']
        test(Path(work))
