#!/usr/bin/env python3
"""Exercise the actual OpenDuet EFI code and CDB filter with an in-memory UFS unit."""
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import zlib

HERE = Path(__file__).resolve().parent

def extract(begin, end):
    return source[source.index(begin):source.index(end, source.index(begin))]


PRE = '''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "Efi.h"
#define DUET_CEPHEUS_GPU 2
static struct { int flags; } duet_config = {2};
static uint64_t ufs_hc = 0x01d84000;
static int writes, flushes, corrupt = -1, fail;
static uint8_t testbuf[4<<20], bounce[4<<20], written[4<<20];
static uint64_t written_at;
static void say(const char *msg, uint64_t arg) {}
'''

# Only the physical command transport is mocked. The CDB gate above it,
# partition discovery, EFI read/write/flush and archive policy are compiled.
TRANSPORT = '''
	uint64_t lba = be32(cdb + 2);
	assert(lun == 0);
	if (dir == UFS_IN) {
		uint64_t at[] = {1, 2, VA_LAST, VA_END+1, VA_DARWIN+2097152, VA_DARWIN+2621440};
		if (writes && lba == written_at) {
			memcpy(data, written, bytes);
			if (fail == 3) ((uint8_t *)data)[0] ^= 1;
			return EFI_SUCCESS;
		}
		for (int i = 0; i < 6; i++) if (lba == at[i]) {
			assert(bytes == 4096);
			memcpy(data, i < 4 ? va_gpt[i] : va_heads[i-4], bytes);
			if (corrupt == i) ((uint8_t *)data)[123] ^= 1;
			return EFI_SUCCESS;
		}
		return EFI_DEVICE_ERROR;
	}
	if (dir == UFS_NONE) {
		assert(cdb[0] == 0x35 && !data && !bytes);
		flushes++;
		return fail == 2 ? EFI_DEVICE_ERROR : 0;
	}
	assert(cdb[0] == 0x2a && cdb[1] == 8 && dir == UFS_OUT);
	assert(lba >= VA_DARWIN + VA_FIRST && lba + bytes/4096 <= VA_DARWIN + VA_LIMIT);
	memcpy(written, data, bytes);
	written_at = lba;
	writes++;
	return fail == 1 ? EFI_DEVICE_ERROR : 0;
}
'''

RX2 = r"""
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
"""


def rx2_model(tmp, slot):
    # Compile the actual patched RX2 block_poll against the OpenDuet handles.
    model = tmp / f'model-{slot}'
    rx = model / 'rx'
    (rx / 'src').mkdir(parents=True)
    (model / 'OpenDuet.c').write_text(base['patch_duet']((base['DUET'] / 'OpenDuet.c').read_text()))
    src = base['RX2'] / 'src'
    service = rx / 'src/ufs_service.c'
    service.write_bytes((src / 'ufs_service.c').read_bytes())
    ext['apply'](model, rx, slot, tmp, build['pin'])
    handlers = service.read_text()
    poll = handlers[handlers.index('static void\nblock_poll(void)'):]
    poll = poll.replace('__asm__ volatile ("dmb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    block = (src / 'ufs_block.c').read_text().split('/* the bytes of a device path')[0]
    # The x86_64 Mach-O host links .bss with 4 KiB segment alignment.
    block = block.replace('aligned(0x2000)', 'aligned(0x1000)')
    survey = (src / 'ufs_survey.c').read_text()
    crc = survey[survey.index('static uint32_t\nufs_crc32'):survey.index('/*\n * A unit\'s GPT checks itself')]
    return RX2 + block + crc + poll


MAIN = '''
static void boot_model(void) {
	writes = flushes = fail = 0;
	va_part = NULL;
	va_state = VA_LOCKED;
	va_dirty = 0;
	ufs_bounce = bounce;
	memset(ufs_parts, 0, sizeof(ufs_parts));
	ufs_part_count = 0;
	struct ufs_unit *u = &ufs_units[0];
	u->media.block_size = VA_BLOCK;
	u->media.last_block = VA_LAST;
	u->media.read_only = 1;
	u->media.media_id = 1;
	u->bio.media = &u->media;
	u->bio.write_blocks = ufs_write_blocks;
	ufs_partitions(u);
	va_prepare();
}

int main(void) {
	uint8_t zero[4096] = {0}, cdb[10], input[4096];
	for (corrupt = 0; corrupt < 6; corrupt++) {
		boot_model();
		assert(!va_part && va_state == VA_LOCKED && !writes);
	}
	corrupt = -1;
	boot_model();
	assert(va_part && va_state == VA_EMPTY_HEADER && !va_part->media.read_only);
	efi_block_io *d = &va_part->bio;
	efi_block_io *raw = &va_part->unit->bio;
	assert(raw->media->read_only);
	assert(raw->write_blocks(raw, 1, VA_DARWIN+VA_FIRST, 4096, zero) == EFI_WRITE_PROTECTED);
	for (unsigned i = 0; i < ufs_part_count; i++) if (&ufs_parts[i] != va_part)
		assert(ufs_parts[i].media.read_only);
	for (corrupt = 0; corrupt < 6; corrupt++)
		assert(d->write_blocks(d, 1, VA_FIRST, 4096, zero) == EFI_WRITE_PROTECTED);
	corrupt = -1;
	assert(d->write_blocks(d, 1, VA_FIRST+1, 4096, zero) == EFI_WRITE_PROTECTED);
	assert(d->write_blocks(d, 1, VA_FIRST, 8192, testbuf) == EFI_WRITE_PROTECTED);
	assert(d->write_blocks(d, 0, VA_FIRST, 4096, zero) == EFI_MEDIA_CHANGED);
	assert(!writes);
	assert(!d->write_blocks(d, 1, VA_FIRST, 4096, zero));
	assert(d->write_blocks(d, 1, VA_FIRST+1, 4096, zero) == EFI_WRITE_PROTECTED);
	assert(!d->flush_blocks(d) && writes == 1 && flushes == 1);
	for (uint64_t l = 0; l < CEPHEUS_DARWIN_BLOCKS; l += 1023) {
		if (l >= VA_FIRST && l < VA_LIMIT) continue;
		assert(d->write_blocks(d, 1, l, 4096, zero) == EFI_WRITE_PROTECTED);
	}
	assert(d->write_blocks(d, 1, VA_LIMIT-1, 8192, testbuf) == EFI_WRITE_PROTECTED);
	assert(d->write_blocks(d, 1, VA_FIRST-1, 8192, testbuf) == EFI_WRITE_PROTECTED);
	assert(d->write_blocks(d, 1, UINT64_MAX, 4096, zero) == EFI_INVALID_PARAMETER);
	assert(d->write_blocks(d, 1, VA_FIRST+1, 1, zero) == EFI_BAD_BUFFER_SIZE);
	assert(d->write_blocks(d, 1, VA_FIRST+1, 0, zero) == EFI_WRITE_PROTECTED);
	assert(d->write_blocks(d, 1, VA_FIRST+1, sizeof(testbuf)+4096, testbuf) == EFI_WRITE_PROTECTED);
	assert(writes == 1);
	memset(testbuf, 0xab, sizeof(testbuf));
	assert(!d->write_blocks(d, 1, VA_LIMIT-1024, sizeof(testbuf), testbuf));
	assert(!d->flush_blocks(d));
	memset(testbuf, 0, sizeof(testbuf));
	assert(!d->read_blocks(d, 1, VA_LIMIT-1024, sizeof(testbuf), testbuf));
	assert(!memcmp(testbuf, written, sizeof(testbuf)) && testbuf[0] == 0xab);
	uint64_t next = VA_NEXT;
	uint32_t n = 1, slot = VA_SLOT;
	memcpy(input, zero, 4096);
	memcpy(input, "RDWVAR", 6);
	memcpy(input+8, &n, 4);
	memcpy(input+12, &slot, 4);
	memcpy(input+16, &next, 8);
	memcpy(input+24, &n, 4);
	memcpy(input+32, &n, 4);
	uint32_t crc = crc32_of(input, 56);
	memcpy(input+52, &crc, 4);
	for (int i = 0; i < 56; i++) {
		input[i] ^= 1;
		assert(d->write_blocks(d, 1, VA_FIRST, 4096, input) == EFI_WRITE_PROTECTED);
		input[i] ^= 1;
	}
	assert(!d->write_blocks(d, 1, VA_FIRST, 4096, input));
	assert(!d->flush_blocks(d) && writes == 3 && flushes == 3);
	assert(va_state == VA_LOCKED && d->write_blocks(d, 1, VA_FIRST, 4096, zero) == EFI_WRITE_PROTECTED);
	ufs_cdb10(cdb, 0x2a, VA_DARWIN + VA_FIRST, 1);
	cdb[1] = 8;
	assert(!va_command(0, cdb, 10, UFS_OUT, input, 4096));
	va_armed_lba = VA_DARWIN + VA_FIRST;
	va_armed_bytes = 4096;
	assert(va_command(0, cdb, 10, UFS_OUT, input, 4096));
	assert(!va_command(1, cdb, 10, UFS_OUT, input, 4096));
	assert(!va_command(0, cdb, 10, UFS_OUT, input, 8192));
	for (int i = 0; i < 10; i++) {
		cdb[i] ^= 1;
		assert(!va_command(0, cdb, 10, UFS_OUT, input, 4096));
		cdb[i] ^= 1;
	}
	va_armed_bytes = 0;
	for (int mode = 1; mode < 3; mode++) {
		boot_model();
		fail = mode;
		d = &va_part->bio;
		efi_status st = d->write_blocks(d, 1, VA_FIRST, 4096, zero);
		if (mode == 2) { assert(!st); st = d->flush_blocks(d); }
		assert(st == EFI_DEVICE_ERROR && va_state == VA_LOCKED);
		assert(d->write_blocks(d, 1, VA_FIRST+1, 4096, zero) == EFI_WRITE_PROTECTED);
	}
	boot_model();
	block_shared.parts = 1;
	block_shared.part[0].blocks = VA_END - VA_DARWIN + 1;
	block_shared.part[0].block_size = VA_BLOCK;
	block_keep_last();
	block_bios[0] = &va_part->bio;
	block_shared.ask.count = 1;
	block_shared.ask.op = BLOCK_OP_WRITE;
	block_shared.ask.lba = VA_FIRST;
	memset(testbuf, 0, 4096);
	block_shared.ask.request++;
	block_poll();
	assert(block_shared.answer.status && !writes);  /* ufs_write=0 */
	block_write_part = 0;
	uint64_t denied[] = {VA_FIRST - 1, VA_LIMIT, UINT64_MAX};
	for (int k = 0; k < 3; k++) {
		block_shared.ask.request++;
		block_shared.ask.lba = denied[k];
		block_poll();
		assert(block_shared.answer.status && !writes);
	}
	block_shared.ask.lba = VA_FIRST;
	block_shared.ask.request++;
	block_poll();
	assert(!block_shared.answer.status && block_writes == 1 && writes == 1 && flushes == 1);
	block_shared.ask.lba = VA_FIRST + 1;
	block_shared.ask.request++;
	fail = 3;
	block_poll();
	assert(block_shared.answer.status == (int64_t)EFI_ERR(10)); /* readback mismatch */
	assert(block_writes == 1 && writes == 2 && flushes == 2);
	return 0;
}
'''


def fixture(index, generation):
    data = b'test data'
    header = struct.pack('<8sIIQQQQII', b'RDWVAR', 1, index, generation,
                         len(data), 1, 42, zlib.crc32(data), 0)
    header = header[:-4] + struct.pack('<I', zlib.crc32(header))
    return header.ljust(4096, b'\0') + data.ljust(4096, b'\0')


def refuse(fn, *args):
    try:
        fn(*args)
    except ValueError:
        return
    raise AssertionError('unsafe backup accepted')


with runpy.run_path(str(HERE.parent / 'test-ufs-var.py'))['synthetic_profile'](), tempfile.TemporaryDirectory() as work:
    ext = runpy.run_path(str(HERE / 'venus-loader-archive.py'))
    base = runpy.run_path(str(HERE / 'venus-loader.py'))
    build = runpy.run_path(str(HERE / 'build-venus-loader.py'))
    source = ext['patch_duet'](base['patch_duet']((base['DUET'] / 'OpenDuet.c').read_text()))
    gpt = build['pin'](ext['ufs']['GPT_PATH'], ext['ufs']['GPT_SHA256'])
    tmp = Path(work)
    code = (PRE + extract('static int bytes_same', 'static size_t cstrlen') +
            extract('static uint32_t be32', 'static uint64_t cells') +
            extract('#define UFS_IS ', 'static uint32_t ufs_rd') +
            extract('#include "venus-archive-bindings.h"', '	if (ufs_list == NULL || ufs_dead') +
            TRANSPORT + extract('static void ufs_cdb10', 'static void ufs_start(void)') +
            extract('static uint32_t le32(const uint8_t *p)\n{', '/* a PE32+'))
    read = ext['backup_headers']
    for slot in (0, 1):
        for i in range(2):
            (tmp / f'archive-{i}.bin').write_bytes(fixture(i, 2 if i == slot else 3))
        refuse(read, 1 - slot, tmp)
        headers, records = read(slot, tmp)
        assert records[1 - slot]['generation'] == 3
        (tmp / 'venus-archive-bindings.h').write_text(ext['bindings'](slot, gpt, headers, 4))
        (tmp / 'test.c').write_text(code + rx2_model(tmp, slot) + MAIN)
        subprocess.run(['clang', '-I', base['DUET'], '-I', base['RX2'], '-O1', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', tmp / 'test.c', '-o', tmp / 'test'], check=True)
        subprocess.run([tmp / 'test'], check=True)
        for pos in (0, 128, 4096):
            bad = bytearray(fixture(slot, 2))
            bad[pos] ^= 1
            (tmp / f'archive-{slot}.bin').write_bytes(bad)
            refuse(read, slot, tmp)
        (tmp / f'archive-{slot}.bin').write_bytes(fixture(slot, 3))
        refuse(read, slot, tmp)
        (tmp / f'archive-{slot}.bin').write_bytes(bytes(4096))
        assert read(slot, tmp)[1][slot]['state'] == 'empty'
print('OpenDuet and RX2 archive checks passed for both slots, including write, flush and readback failures')
