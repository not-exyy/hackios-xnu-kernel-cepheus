#!/usr/bin/env python3
"""Exercise the actual RX2 resident reader and payload parser on a local MI9UFS01 file."""
from hashlib import sha256
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import zlib

here = Path(__file__).resolve().parent
rx = runpy.run_path(str(here/'resident-rx2.py'))
src = rx['VENUS']['RX2']/'src'
storage = runpy.run_path(str(here.parent / 'ufs_var.py'))
gpt = storage['GPT_PATH']
if gpt is None:
    raise SystemExit('Set CEPHEUS_UFS_PROFILE for this private bundle')
bundle = Path(sys.argv[1]).resolve()
data = bundle.read_bytes()
magic, fl, xn, fh, xh = struct.unpack_from('<8sQQ32s32s', data)
flash, xnup = data[4096:4096+fl], data[4096+fl:4096+fl+xn]
assert magic == b'MI9UFS01' and len(flash) == fl and len(xnup) == xn
assert fh == sha256(flash).digest() and xh == sha256(xnup).digest()
assert sha256(gpt.read_bytes()).hexdigest() == rx['GPT']
bindings, digests = rx['bindings'](flash, xnup)
assert digests['header'] == sha256(data[:4096]).hexdigest()
# Parse the copy of the recovery image inside the package and test the actual
# bootstrap XNUP. Require the exact expected digests inside its loader.efi.
recovery = data[(4096 + fl + xn + 4095) & ~4095:]
assert recovery.startswith(b'ANDROID!') and struct.unpack_from('<II', recovery, 36) == (2048, 1)
expanded = zlib.decompress(recovery[2048:], 31)
tag, version, offset, base, size = struct.unpack_from('<4sI3Q', expanded, 64)
assert (tag, version, base, size) == (b'ODCF', 1, 0xf0000000, 0x04000000)
bootstrap = expanded[offset:]
assert bootstrap[:4] == b'XNUP' and len(bootstrap) < xn
tag, n, flags = struct.unpack_from('<16sII', bootstrap, 8)
assert tag.rstrip(b'\0') == b'loader.efi' and not flags
loader = bootstrap[32:32+n]
assert loader[:2] == b'MZ' and b'resident diagnostics only' in loader
assert all(bytes.fromhex(value) in loader for value in digests.values())
for old, new in ((b'loader_return_after=0', b'loader_return_after=1'),
                 (b'gpu_lease_renew=1', b'gpu_lease_renew=0'), (b'ufs_native=0', b'ufs_native=1')):
    try:
        rx['check_xnup'](xnup.replace(old, new))
        raise AssertionError('unsafe XNUP accepted')
    except ValueError:
        pass
del data, flash, xnup

payload = (src/'payload.c').read_text()
payload = (
    payload[:payload.index('};')+2] + '\n' +
    payload[payload.index('static unsigned\ndigit_of'):payload.index('static int\nnumber_given')] +
    payload[payload.index('static int\npayload_text'):])
gpt_read = (src/'gpt_snapshot.c').read_text()
gpt_read = gpt_read[gpt_read.index('static const char *\ngpt_darwin_read'):]
model = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#define PAYLOAD_BASE ((uintptr_t)image)
#include "conventions.h"
#include "download.c"
#define print(...) ((void)0)
#define str_eq(x,y) (strcmp((x),(y)) == 0)
#define starts_with(x,y) (strncmp((x),(y),strlen(y)) == 0)
#define EFI_ERROR(e) (e)
#define READ_SIZE (4096 + RESIDENT_FLASH_SIZE + ((RESIDENT_XNUP_SIZE+4095)&~4095ULL))
static _Alignas(4096) uint8_t image[RESIDENT_XNUP_SIZE], flash[RESIDENT_FLASH_SIZE],
    disk[READ_SIZE], block_buffer[2<<20], gpt_snapshot_data[20480];
static uint8_t bootstrap[BOOT_SIZE];
static uint64_t gpt_snapshot_size, win_size, win_base, resident_rd_size, pos;
static int screen_quiet, available, failure, runs, pokes, gate;
static void *USB;
static jmp_buf done;
static void wdt_pet(void) { ++pokes; }
static void fb_reply(const char *status, const char *err) { assert(str_eq(status,"FAIL")); gate = 0; }
static void check_command(const char *cmd, int busy) {
    gate = 1;
    /* DIAGNOSTICS */
}
static void stall(int t) { longjmp(done, 3); }
static struct { void (*stall)(int); } bs = {stall}, *BS = &bs;
struct media { uint64_t block_size, media_id; };
struct block {
    struct media *media;
    int (*read_blocks)(struct block *, uint64_t, uint64_t, uint64_t, uint8_t *);
};
static int read_blocks(struct block *b, uint64_t id, uint64_t lba, uint64_t n, uint8_t *dst) {
    assert(lba == CEPHEUS_DARWIN_FIRST + 2042368 + pos/4096);
    assert(n && !(n%4096) && n <= sizeof(block_buffer) && pos+n <= READ_SIZE);
    if (failure == 2 && pos+n == READ_SIZE) return 1;
    if (failure == 3 && pos == 4096) gpt_snapshot_data[60] ^= 1;
    memcpy(dst,disk+pos,n);
    pos += n;
    return 0;
}
static struct media medium = {4096,0};
static struct block blk = {&medium,read_blocks}, *gpt_snapshot_bio = &blk;
static const char *gpt_snapshot(uint64_t unit) {
    assert(unit == 0);
    gpt_snapshot_size = sizeof(gpt_snapshot_data);
    if (failure == 4) return "bad GPT";
    return NULL;
}
static int usb_start(void) { USB = &available; return available; }
static void usb_command_loop(void) { assert(USB && available); longjmp(done,2); }
static void reboot(void) { longjmp(done,1); }
static void compose_logs(void *x, unsigned y) {}
static void set_result(const char *res, int cp, int reason) {}
static void flush_log(void) {}
/* PAYLOAD */
static int choose_window(struct payload_info *pi) {
    win_size = RESIDENT_RD_OFFSET + RESIDENT_RD_RESERVE + (failure==5 ? 1024 : sizeof(flash));
    win_base = (uintptr_t)flash - RESIDENT_RD_OFFSET;
    return true;
}
static int run_kernel(int cp, uint64_t n) {
    assert(!cp && !n && pos == READ_SIZE && resident_rd_size == sizeof(flash));
    assert(!memcmp(flash,disk+4096,sizeof(flash)));
    assert(!memcmp(image,disk+4096+sizeof(flash),sizeof(image)));
    assert((USB != NULL) == available && pokes > READ_SIZE/(2<<20));
    ++runs;
    return 1;
}
/* GPT_READ */
#include "resident-rx2.h"
static void exercise(int usb, int fault, int ok) {
    struct payload_info pi;
    pos = pokes = resident_rd_size = runs = 0;
    failure = fault;
    available = usb;
    struct payload_header *ph=(void *)image;
    memcpy(image,bootstrap,sizeof(bootstrap));
    int outcome = setjmp(done);
    if (!outcome) resident_start(&pi);
    if (ok) assert(runs == 1 && outcome == 1);
    else assert(!runs && !resident_rd_size && !ph->magic && outcome == (usb ? 2 : 3));
}
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1],"rb");
    assert(f && fread(disk,1,READ_SIZE,f)==READ_SIZE);
    fclose(f);
    f = fopen(argv[2],"rb");
    assert(f && fread(gpt_snapshot_data,1,sizeof(gpt_snapshot_data),f)==sizeof(gpt_snapshot_data));
    fclose(f);
    f = fopen(argv[3],"rb");
    assert(f && fread(bootstrap,1,sizeof(bootstrap),f)==sizeof(bootstrap));
    fclose(f);
    assert(resident_read(RESIDENT_START-4096,4096));
    assert(resident_read(RESIDENT_START,0));
    assert(resident_read(RESIDENT_END-4096,8192));
    assert(resident_read(RESIDENT_START+1,4096));
    assert(resident_read(RESIDENT_START,RESIDENT_CHUNK+4096));
    assert(resident_read(UINT64_MAX-4095,8192));
    check_command("oem stop",1); assert(gate);
    check_command("oem screenshot",1); assert(gate);
    check_command("oem log",1); assert(gate);
    check_command("oem venus",1); assert(gate);
    check_command("getvar:result",1); assert(gate);
    check_command("upload",1); assert(gate);
    check_command("reboot",0); assert(gate);
    check_command("reboot",1); assert(!gate);
    check_command("oem run",0); assert(!gate);
    check_command("oem read recovery 0 1000",0); assert(!gate);
    check_command("oem darwin-read 0 0 1000",0); assert(!gate);
    check_command("download:00000100",0); assert(!gate);
    exercise(0,0,1);
    exercise(1,0,1);
    exercise(0,2,0);
    exercise(1,4,0);
    exercise(0,5,0);
    exercise(1,3,0);
    assert(pos==4096+(2<<20));
    exercise(1,0,0);
    assert(!pos);
    gpt_snapshot_data[60] ^= 1;
    uint64_t targets[] = {0, 9, 64, 4095, 4096+sizeof(flash)-1, 4096+sizeof(flash)+sizeof(image)-1};
    for (unsigned i=0; i<sizeof(targets)/sizeof(*targets); ++i) {
        disk[targets[i]] ^= 1;
        exercise(i%2,0,0);
        disk[targets[i]] ^= 1;
    }
    puts("PASS resident boot with/without USB, cold return, diagnostics, GPT pin, short reads, bounds, header and payload rejection");
}
'''
model = ('#include <stdint.h>\n' + storage['profile_header']() + bindings + model.replace('/* DIAGNOSTICS */', rx['DIAGNOSTICS'])
         .replace('/* PAYLOAD */', payload).replace('/* GPT_READ */', gpt_read))
with tempfile.TemporaryDirectory() as work:
    c, exe = Path(work)/'model.c', Path(work)/'model'
    boot = Path(work)/'bootstrap.xnup'
    boot.write_bytes(bootstrap)
    c.write_text(f'#define BOOT_SIZE {len(bootstrap)}\n'+model)
    subprocess.run(['clang','-std=c11','-O2','-Wall','-Werror','-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all','-I'+str(here),'-I'+str(src),str(c),'-o',str(exe)],check=True)
    subprocess.run([str(exe),str(bundle),str(gpt),str(boot)],check=True)
