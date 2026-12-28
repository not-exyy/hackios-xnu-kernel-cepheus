#!/usr/bin/env python3
"""Exercise the RX2 live Venus export offline, with a synthetic XNU RAM window."""
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
loader = runpy.run_path(str(HERE / 'venus-loader.py'))
src = loader['RX2'] / 'src'
other = (src / 'othercore.c').read_text()
live = other[other.index('struct kernel_live {'):other.index('/* the geometry of the frame')]
for line in other.splitlines():
    if line.startswith(('#define KERNEL_LIVE_MAGIC ', '#define KERNEL_LIVE_MAGIC2 ')):
        live += line + '\n'
for line in (src / 'conventions.h').read_text().splitlines():
    if line.startswith(('#define KERNEL_VIRT_BASE ', '#define PANIC_LOG_RESERVE ')):
        live += line + '\n'

# Compile the inserted branch itself and prove that the original command handlers
# are byte-identical after removing that one insertion.
original = (src / 'commands.c').read_text()
patched = loader['patch_commands'](original)
assert patched.count('str_eq(cmd, "oem venus")') == 1
at = patched.index('\t\t} else if (str_eq(cmd, "oem venus"))')
tail = patched.index('\t\t} else if (starts_with(cmd, "oem stop"))')
assert patched[:at] + patched[tail:] == original

PRE = r'''
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
'''

MAIN = r'''
static struct kernel_live *running_live;
static uint64_t win_base, win_size, running_slide;
static const char *staged_data;
static uint64_t staged_len;
static uint64_t *desc;
static int flip, checks, reply;

static void flush_dcache(uint64_t a, uint64_t end)
{
    assert(a >= win_base && end > a && end <= win_base + win_size - PANIC_LOG_RESERVE);
    if (end - a <= 16) return;
    /* Change publication state while the loader is checking the payload. */
    if (flip == 1) desc[1]++;
    if (flip == 2) desc[0] += 8;
    if (flip == 3) running_live->stop = 1;
}

#include "venus-loader-export.h"

static bool str_eq(const char *a, const char *b) { return !strcmp(a, b); }

static void fb_reply(const char *status, const char *detail)
{
    assert(reply == -1);
    assert(str_eq(status, "OKAY") || str_eq(status, "FAIL"));
    reply = str_eq(status, "OKAY");
    assert(reply == !*detail);
}

static int command(const char *cmd)
{
    reply = -1;
    if (false) {
    /* RX2 branch */
    }
    return reply;
}

static void expect(int ok)
{
    assert(command("oem venus") == ok);
    if (ok) assert((uintptr_t)staged_data == desc[0] && staged_len == desc[1]);
    else assert(!staged_data && !staged_len);
    checks++;
}

int main(void)
{
    win_size = (52ULL << 20) + PANIC_LOG_RESERVE;
    void *base = calloc(1, win_size);
    assert(base);
    win_base = (uintptr_t)base;
    running_slide = win_base - KERNEL_VIRT_BASE;
    uint64_t lo = win_base + 4096, hi = lo + 8192;
    uint64_t end = win_base + win_size - PANIC_LOG_RESERVE;
    uint64_t pa = end - (48ULL << 20);
    struct kernel_live *live = (void *)lo;
    desc = (uint64_t *)(lo + 4096);
    live->magic = KERNEL_LIVE_MAGIC;
    live->magic2 = KERNEL_LIVE_MAGIC2;
    live->magic3 = KERNEL_LIVE_MAGIC3;
    live->magic4 = KERNEL_LIVE_MAGIC4;
    live->recording = (uintptr_t)desc - running_slide;
    running_live = live;
    assert(command("oem venus 0 4096") == -1);
    assert(command("oem recording") == -1);

    /* No binding, then an empty descriptor, an incomplete publication and a bad header. */
    expect(0);
    venus_recording_bind(live, running_slide, lo, hi);
    assert(venus_recording_pa == (uintptr_t)desc);
    expect(0);
    desc[1] = 32;
    expect(0);
    desc[0] = pa;
    expect(0);
    uint64_t *h = (uint64_t *)pa;
    memcpy(h, "VNSAVC01", 8);
    h[1] = 1280ULL | (720ULL << 32);
    h[3] = 32;
    for (unsigned source=0; source<=4; source++) {
        h[2] = 120ULL | ((uint64_t)source << 32);
        expect(source >= 1 && source <= 3);
    }
    h[2] = 120ULL | (1ULL << 32);
    expect(1);
    for (int j = 0; j < 4; j++) {
        uint64_t old = h[j];
        h[j] = 0;
        expect(0);
        h[j] = old;
    }
    h[1] ^= 1ULL << 32;
    expect(0);
    h[1] ^= 1ULL << 32;
    h[1] ^= 1;
    expect(0);
    h[1] ^= 1;

    /* Both inclusive limits, an overrun into the panic log, and wrapped ranges. */
    desc[1] = h[3] = 31;
    expect(0);
    desc[1] = h[3] = 48ULL << 20;
    expect(1);
    desc[0] += 8;
    expect(0);
    desc[0] = pa - 16;
    uint64_t *too_big = (uint64_t *)desc[0];
    memmove(too_big, h, 32);
    desc[1] = too_big[3] = (48ULL << 20) + 1;
    expect(0);
    memmove(h, too_big, 32);
    desc[0] = pa;
    desc[1] = h[3] = 4096;
    expect(1);
    uint64_t bad[] = {0, 1, pa + 1, win_base - 8, end - 8, end, end + 1, UINT64_MAX, UINT64_MAX - 7};
    for (size_t j = 0; j < sizeof(bad) / sizeof(*bad); j++) {
        desc[0] = bad[j];
        expect(0);
    }
    desc[0] = pa;
    desc[1] = UINT64_MAX;
    expect(0);
    desc[1] = 4096;

    /* STOP and descriptor changes before or during a request must clear stale staging. */
    for (flip = 1; flip <= 3; flip++) {
        expect(0);
        desc[1] = 4096;
        desc[0] = pa;
        live->stop = 0;
    }
    flip = 0;
    expect(1);
    live->stop = 1;
    expect(0);
    live->stop = 0;
    running_live = NULL;
    expect(0);
    running_live = live;
    live->recording += 8;
    expect(0);
    live->recording -= 8;

    /* The descriptor itself must be inside the loaded kernel. */
    venus_recording_bind(live, running_slide, lo, (uintptr_t)desc + 15);
    expect(0);
    venus_recording_bind(live, running_slide, lo, (uintptr_t)desc + 16);
    expect(1);
    venus_recording_bind(NULL, running_slide, lo, hi);
    expect(0);
    venus_recording_bind(live, running_slide, lo, end + 1);
    expect(0);
    venus_recording_bind(live, running_slide, lo, hi);
    expect(1);
    live->magic2 = 0;
    venus_recording_bind(live, running_slide, lo, hi);
    expect(0);
    printf("RX2 oem venus passed %d publication checks and exact command matching\n", checks);
    free(base);
    return 0;
}
'''

source = PRE + live + MAIN.replace('/* RX2 branch */', patched[at:tail])
with tempfile.TemporaryDirectory() as work:
    exe = Path(work) / 'test-export'
    subprocess.run(['clang', '-x', 'c', '-', '-I', HERE, '-O1', '-Wall', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-o', exe],
                   input=source.encode(), check=True)
    subprocess.run([exe], check=True)
