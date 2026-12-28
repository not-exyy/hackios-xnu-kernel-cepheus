#!/usr/bin/env python3
"""Exercise the RAM-only Mi 9 installer against memory, never a device."""
from hashlib import sha256
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
PRE = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "Efi.h"
#define DUET_CEPHEUS_GPU 2
static struct { int flags; } duet_config = {2};
static uint64_t ufs_hc = 0x01d84000;
static int ri_matches(const uint8_t *, unsigned);
static int writes, flushes, corrupt = -1, fail;
static uint8_t bounce[4 << 20];
static void say(const char *msg, uint64_t arg) {}
'''

# Only controller transport is replaced, after the final CDB filter.
TRANSPORT = r'''
    extern uint8_t disk[];
    uint64_t lba = be32(cdb + 2);
    assert(lun == 0);
    if (dir == UFS_NONE) {
        assert(cdb[0] == 0x35 && !data && !bytes && flushes + 1 == writes);
        flushes++;
        return fail == 2 ? EFI_DEVICE_ERROR : 0;
    }
    if (dir == UFS_IN) {
        uint64_t at[] = {1, 2, VA_LAST, VA_END+1};
        for (int i = 0; i < 4; i++) if (lba == at[i]) {
            assert(bytes == 4096);
            memcpy(data, va_gpt[i], bytes);
            if (corrupt == i) ((uint8_t *)data)[123] ^= 1;
            return EFI_SUCCESS;
        }
    }
    assert(lba >= VA_DARWIN+RI_FIRST && lba+bytes/4096 <= VA_DARWIN+VA_LIMIT);
    uint8_t *sector = disk + (lba - VA_DARWIN - RI_FIRST) * RI_BLOCK;
    if (dir == UFS_IN) {
        assert(cdb[0] == 0x28);
        if (fail == 4) return EFI_DEVICE_ERROR;
        memcpy(data, sector, bytes);
        if (writes && fail == 3) ((uint8_t *)data)[bytes-1] ^= 1;
        return 0;
    }
    assert(dir == UFS_OUT && cdb[0] == 0x2a && cdb[1] == 8);
    assert(data == ufs_bounce && va_armed_bytes == bytes && ri_matches(data, writes));
    assert(writes == flushes && lba == VA_DARWIN + ri_lba(writes) && bytes == ri_size(writes));
    for (unsigned j = 0; j < bytes; j++) assert(!sector[j]);
    writes++;
    if (fail == 1) return EFI_DEVICE_ERROR;
    memcpy(sector, data, bytes);
    return 0;
}
uint8_t disk[RI_BYTES];
'''

RX = r'''
static uint8_t expected[RI_BYTES], payload[RI_CHUNK], block_buffer[RI_CHUNK];
static const void *staged_data;
static uint64_t staged_len;
static int download_to_ramdisk, dsu_patch_data;
static const struct { const char *name; } platform = {"cepheus"}, *PLAT = &platform;
#define PAYLOAD_BASE payload
#define format_into snprintf
#define str_eq(a,b) (!strcmp((a),(b)))
#define starts_with(a,b) (!strncmp((a),(b),strlen(b)))
#define wdt_pet() ((void)0)
static char reply[64];
static void fb_reply(const char *code, const char *text) {
    snprintf(reply, sizeof(reply), "%s%s", code, text);
}
static efi_block_io *partition_named(const char *s) {
    return !strcmp(s,"darwin") && va_part ? &va_part->bio : NULL;
}
'''

MAIN = r'''
static void boot_model(void) {
    ri_downloaded = ri_locked = ri_index = 0;
    writes = flushes = fail = 0;
    va_part = NULL;
    va_state = VA_LOCKED;
    va_dirty = va_index = va_armed_bytes = 0;
    ufs_bounce = bounce;
    memset(ufs_parts, 0, sizeof(ufs_parts));
    ufs_part_count = 0;
    struct ufs_unit *u = &ufs_units[0];
    u->media.block_size = RI_BLOCK;
    u->media.last_block = VA_LAST;
    u->media.read_only = 1;
    u->media.media_id = 1;
    u->bio.media = &u->media;
    u->bio.write_blocks = ufs_write_blocks;
    ufs_partitions(u);
    va_prepare();
}

static void stage(unsigned i) {
    assert(!ri_command("download:", 0));
    ri_downloaded = ri_size(i);
    memcpy(payload, expected + (ri_lba(i) - RI_FIRST) * RI_BLOCK, ri_downloaded);
}

static void command(const char *cmd, const char *response) {
    reply[0] = 0;
    assert(ri_command(cmd, 0));
    if (strcmp(reply, response)) fprintf(stderr, "%s -> %s, expected %s\n", cmd, reply, response);
    assert(!strcmp(reply, response));
}

static void save(unsigned i) {
    char cmd[40];
    snprintf(cmd, sizeof(cmd), "oem resident-write %u", i);
    stage(i);
    command(cmd, "OKAY");
    assert(writes == i+1 && flushes == writes);
}

int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb");
    assert(f && fread(expected, 1, RI_BYTES, f) == RI_BYTES && fgetc(f) == EOF);
    fclose(f);
    for (corrupt = 0; corrupt < 4; corrupt++) {
        boot_model();
        assert(!va_part && va_state == VA_LOCKED && !writes);
    }
    corrupt = -1;
    boot_model();
    assert(va_part && va_state == VA_READY && !va_part->media.read_only);
    efi_block_io *d = &va_part->bio, *raw = &va_part->unit->bio;
    assert(raw->media->read_only);
    assert(raw->write_blocks(raw, 1, VA_DARWIN+RI_FIRST+1, RI_CHUNK, payload) == EFI_WRITE_PROTECTED);
    for (unsigned i = 0; i < ufs_part_count; i++) if (&ufs_parts[i] != va_part)
        assert(ufs_parts[i].media.read_only);
    uint64_t deny[] = {0, 1, RI_FIRST-1, RI_FIRST, RI_FIRST+2, VA_LIMIT-1, VA_LIMIT,
        2075136, 2091520, 2097152, 2621440, 3145728, UINT64_MAX};
    stage(0);
    for (unsigned i = 0; i < sizeof(deny)/sizeof(*deny); i++)
        assert(d->write_blocks(d, 1, deny[i], ri_size(0), payload));
    assert(d->write_blocks(d, 1, RI_FIRST+1, ri_size(0)-4096, payload));
    assert(d->write_blocks(d, 0, RI_FIRST+1, ri_size(0), payload) == EFI_MEDIA_CHANGED);
    assert(!writes && !flushes);
    uint8_t cdb[10];
    ufs_cdb10(cdb, 0x2a, VA_DARWIN+RI_FIRST+1, 512);
    cdb[1] = 8;
    assert(!va_command(0, cdb, 10, UFS_OUT, bounce, RI_CHUNK));
    va_state = VA_LOCKED;
    va_armed_lba = VA_DARWIN+RI_FIRST+1;
    va_armed_bytes = RI_CHUNK;
    assert(va_command(0, cdb, 10, UFS_OUT, bounce, RI_CHUNK));
    assert(!va_command(0, cdb, 10, UFS_OUT, payload, RI_CHUNK));
    assert(!va_command(1, cdb, 10, UFS_OUT, bounce, RI_CHUNK));
    for (int i = 0; i < 10; i++) {
        cdb[i] ^= 1;
        assert(!va_command(0, cdb, 10, UFS_OUT, bounce, RI_CHUNK));
        cdb[i] ^= 1;
    }
    for (int i = 0; i < 4; i++) {
        boot_model();
        corrupt = i;
        stage(0);
        command("oem resident-write 0", "FAILLUN or GPT mismatch");
        assert(!writes);
        corrupt = -1;
    }
    boot_model();
    command("getvar:resident-id", "OKAY" RI_ID);
    command("getvar:resident-next", "OKAY0");
    command("oem resident-write 0", "FAILstage one complete expected piece");
    stage(0);
    command("oem resident-write 1", "FAILout of order or locked");
    command("oem resident-write 0 extra", "FAILout of order or locked");
    command("oem resident-write 00", "FAILout of order or locked");
    command("oem run", "FAILresident installer only");
    command("oem dsu", "FAILresident installer only");
    command("oem ramdisk", "FAILresident installer only");
    command("flash:boot", "FAILresident installer only");
    assert(!ri_command("oem gpt 0", 0) && !ri_command("oem darwin-read 0 0 1000", 0));
    assert(!ri_command("oem read recovery 0 1000", 0) && !ri_command("upload", 0));
    stage(0);
    payload[ri_size(0)-1] ^= 1;
    command("oem resident-write 0", "FAILstaged SHA256 mismatch");
    command("getvar:resident-next", "OKAYlocked");
    assert(!writes && !flushes);
    for (int pos = 0; pos <= 1; pos++) {
        boot_model();
        disk[pos ? RI_BYTES-1 : 0] = 1;
        stage(0);
        command("oem resident-write 0", "FAILtarget nonzero or unreadable");
        assert(!writes && !flushes);
        disk[pos ? RI_BYTES-1 : 0] = 0;
    }
    for (int mode = 1; mode <= 4; mode++) {
        boot_model();
        fail = mode;
        stage(0);
        assert(ri_command("oem resident-write 0", 0) && !strncmp(reply, "FAIL", 4));
        command("getvar:resident-next", "OKAYlocked");
        assert(va_state == VA_LOCKED && writes == (mode != 4));
        assert(va_part->media.read_only);
        for (int i = 0; i < 4096; i++) assert(!disk[i]);
        memset(disk, 0, RI_BYTES);
    }
    boot_model();
    save(0);
    command("getvar:resident-next", "OKAY1");
    disk[RI_BLOCK+RI_CHUNK] ^= 1;
    stage(1);
    command("oem resident-write 1", "FAILtarget nonzero or unreadable");
    assert(writes == 1);
    memset(disk, 0, RI_BYTES);
    boot_model();
    for (unsigned i = 0; i < RI_COUNT-1; i++) save(i);
    disk[4096] ^= 1;
    stage(RI_COUNT-1);
    char last[40];
    snprintf(last, sizeof(last), "oem resident-write %u", RI_COUNT-1);
    command(last, "FAILstored body mismatch, header withheld");
    assert(writes == RI_COUNT-1 && flushes == writes);
    for (int i = 0; i < 4096; i++) assert(!disk[i]);
    memset(disk, 0, RI_BYTES);
    boot_model();
    for (unsigned i = 0; i < RI_COUNT; i++) save(i);
    command("getvar:resident-next", "OKAYdone");
    assert(va_state == VA_LOCKED && va_part->media.read_only);
    command(last, "FAILout of order or locked");
    assert(!memcmp(expected, disk, RI_BYTES));
    boot_model();
    stage(0);
    command("oem resident-write 0", "FAILtarget nonzero or unreadable");
    assert(!writes && !memcmp(expected, disk, RI_BYTES));
    printf("Verified %u bytes in %u pieces, including header last\n", RI_BYTES, RI_COUNT);
    return 0;
}
'''


def fixture():
    flash = bytes(range(256)) * (CHUNK // 256)
    xnup = b'XNUP' + bytes(348)
    image = bytearray(BLOCK)
    struct.pack_into('<8sI', image, 0, b'ANDROID!', 2048)
    struct.pack_into('<II', image, 36, 2048, 1)
    header = EXT['HEADER'].pack(b'MI9UFS01', len(flash), len(xnup), sha256(flash).digest(), sha256(xnup).digest())
    return header.ljust(BLOCK, b'\0') + flash + xnup.ljust(BLOCK, b'\0') + bytes(image)


def run(data):
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        od, rx = tmp / 'OpenDuet', tmp / 'rx2'
        shutil.copytree(BASE['DUET'], od)
        shutil.copytree(BASE['RX2'], rx)
        BASE['apply'](od, rx)
        info = EXT['apply'](od, rx, data)
        source = (od / 'OpenDuet.c').read_text()
        assert 'VA_SLOT' not in source and 'va_heads' not in source
        commands = (rx / 'src/commands.c').read_text()
        assert commands.index('if (ri_command(cmd, busy))') < commands.index('if (!arc_lease_permits(cmd))')
        assert 'total != ri_size(ri_index)' in commands
        assert 'if (got == total) {\n\t\t\t\tri_downloaded = total;' in commands
        assert info['pieces'][-1]['offset'] == 0 and info['sha256'] == sha256(data).hexdigest()

        def extract(begin, end):
            return source[source.index(begin):source.index(end, source.index(begin))]

        code = (PRE + extract('static int bytes_same', 'static size_t cstrlen') +
                extract('static uint32_t be32', 'static uint64_t cells') +
                extract('#define UFS_IS ', 'static uint32_t ufs_rd') +
                extract('#include "venus-resident-bindings.h"', '\tif (ufs_list == NULL || ufs_dead') +
                TRANSPORT + extract('static void ufs_cdb10', 'static void ufs_start(void)') +
                extract('static uint32_t le32(const uint8_t *p)\n{', '/* a PE32+') +
                RX + (HERE / 'resident-install-rx2.h').read_text() + MAIN)
        # Native host addresses can be above 4 GiB. Model OpenDuet's private
        # bounce allocation below the 32-bit DMA limit as on the phone.
        code = EXT['once'](code, 'int bounce = pa + chunk > 0x100000000ULL || (pa & 3);',
                           'int bounce = (pa & 3) != 0;')
        (tmp / 'test.c').write_text(code)
        (tmp / 'package').write_bytes(data)
        subprocess.run(['clang', '-I', od, '-O2', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        tmp / 'test.c', '-o', tmp / 'test'], check=True)
        subprocess.run([tmp / 'test', tmp / 'package'], check=True)


if __name__ == '__main__':
    with runpy.run_path(str(HERE.parent / 'test-ufs-var.py'))['synthetic_profile']():
        EXT = runpy.run_path(str(HERE / 'resident-install.py'))
        BASE = EXT['BASE']
        BLOCK = EXT['BLOCK']
        CHUNK = EXT['CHUNK']
        data = fixture()
        for pos in (0, 8, 16, 24, 56, 88, BLOCK, BLOCK+CHUNK, BLOCK+CHUNK+511, len(data)-BLOCK):
            bad = bytearray(data)
            bad[pos] ^= 1
            try:
                EXT['validate'](bytes(bad))
            except ValueError:
                continue
            raise AssertionError(f'Bad metadata accepted at {pos}')
        run(data)
        if len(sys.argv) > 1:
            run(Path(sys.argv[1]).read_bytes())
