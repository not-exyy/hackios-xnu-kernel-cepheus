#!/usr/bin/env python3
"""Offline RX2 protocol and resumable RDWVAR read tests. No USB linkage or calls."""
import os
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import zlib

HERE = Path(__file__).resolve().parent
MOCK = r'''
#include <assert.h>
static char reply[64];
static int stage, sent_header, available, uploaded, requests, bad;
static unsigned staged, got;
static uint64_t base;
static void connect_rx2(void)
{
    bad = atoi(getenv("BAD"));
}

static void send_command(const char *cmd)
{
    assert(!*reply && !available);
    if (!strcmp(cmd, "getvar:board")) strcpy(reply, "OKAYcepheus");
    else if (!strcmp(cmd, "getvar:usb")) strcpy(reply, "OKAYrx2 a=1");
    else if (!strcmp(cmd, "getvar:result")) strcpy(reply, bad == 1 ? "OKAYrunning" : "OKAYidle");
    else if (!strcmp(cmd, "oem gpt 0")) {
        assert(!stage);
        stage = 1;
        base = 0;
        staged = 5 * BLOCK;
        strcpy(reply, "OKAYvalidated primary and backup GPT; read only");
    } else if (!strcmp(cmd, "upload")) {
        assert(stage);
        available = 1;
        got = 0;
        snprintf(reply, sizeof(reply), "DATA%08x", staged + (bad == 3));
    } else {
        assert(!stage);
        assert(sscanf(cmd, "oem darwin-read 0 %" SCNx64 " %x", &base, &staged) == 2);
        base -= FIRST + SLOT * atoi(getenv("INDEX"));
        assert(base < SLOT && staged && staged <= REQUEST && staged <= SLOT - base);
        assert(!(base % BLOCK) && !(staged % BLOCK));
        stage = 2;
        if (!base) sent_header++;
        else if (!requests++) assert(base == strtoull(getenv("START"), NULL, 10));
        strcpy(reply, "OKAYdarwin read only");
    }
}

static unsigned receive(void *buffer, unsigned n)
{
    if (*reply) {
        size_t size = strlen(reply);
        assert(n >= size);
        memcpy(buffer, reply, size);
        *reply = 0;
        return size;
    }
    assert(available && n <= TRANSFER && n <= staged - got);
    int input = open(stage == 1 ? getenv("GPT") : "slot.mock", O_RDONLY);
    assert(input >= 0);
    assert(pread(input, buffer, n, base + got) == (ssize_t)n);
    close(input);
    if ((bad == 2 && stage == 1) || (bad == 4 && sent_header == 2) ||
        (bad == 5 && stage == 2 && base > 0)) ((uint8_t *)buffer)[0] ^= 1;
    got += n;
    if (got == staged) {
        strcpy(reply, bad == 6 && requests == 2 ? "FAIL" : "OKAY");
        stage = 0;
        available = 0;
        uploaded++;
    }
    return bad == 7 ? n-1 : n;
}
'''


def fixture(slot, payload):
    h = struct.pack('<8sIIQQQQII', b'RDWVAR', 1, slot, 100, len(payload), 3, 42, zlib.crc32(payload), 0)
    h = h[:-4] + struct.pack('<I', zlib.crc32(h))
    return h.ljust(4096, b'\0') + payload + bytes(-len(payload) % 4096)


fixture_profile = runpy.run_path(str(HERE.parent / 'test-ufs-var.py'))['synthetic_profile']
with fixture_profile(), tempfile.TemporaryDirectory() as work:
    storage = runpy.run_path(str(HERE.parent / 'ufs_var.py'))
    tmp = Path(work)
    code = (HERE / 'rx2-archive-read.c').read_text()
    model = code[:code.index('/* IOKit */')] + MOCK + code[code.index('/* Protocol */'):]
    assert '#include <IOKit' not in model and 'USBInterface' not in model and 'WritePipe' not in model
    (tmp / 'model.c').write_text(storage['profile_header']() + model)
    subprocess.run(['clang', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', 'model.c', '-lz', '-o', 'model'], cwd=tmp, check=True)
    for slot in (0, 1):
        content = fixture(slot, bytes(range(251)) * 21047)
        device = tmp / 'slot.mock'
        device.write_bytes(content)
        partial = tmp / f'slot-{slot}.partial'

        def run(bad=0, success=False):
            have = partial.stat().st_size if partial.exists() else 0
            start = max(4096, have // 4096 * 4096)
            env = dict(os.environ, GPT=str(storage['GPT_PATH']), INDEX=str(slot), BAD=str(bad), START=str(start))
            result = subprocess.run([tmp / 'model', str(slot), partial], cwd=tmp, env=env, capture_output=True)
            assert result.returncode == (0 if success else 1), result
            assert b'Sanitizer' not in result.stderr, result

        for length in (0, 7, 4096, 4096 + 2**21 + 87, len(content)):
            partial.write_bytes(content[:length])
            run(success=True)
            assert partial.read_bytes() == content
        for failure in range(1, 8):
            partial.write_bytes(b'')
            run(failure)
            if failure == 6:
                assert partial.read_bytes() == content[:4096 + 2**21]
                run(success=True)
                assert partial.read_bytes() == content
        for length in (10, 4096, 55555, len(content) + 1):
            partial.write_bytes(bytes(length))
            run()
            assert partial.read_bytes() == bytes(length)
        partial.write_bytes(b'')
        device.write_bytes(bytes(4096))
        run(success=True)
        assert partial.read_bytes() == bytes(4096)
print('RDWVAR model passed both slots, resume after disconnect, stale backups, short reads and CRC/GPT errors')
