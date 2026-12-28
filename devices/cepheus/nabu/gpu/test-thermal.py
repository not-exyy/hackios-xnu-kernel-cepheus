#!/usr/bin/env python3
"""Compile the two actual GX sampling paths on a TSENS model with no device I/O.

Usage: python3 test-thermal.py COMMON_TREE DARWIN_TREE
The source trees can be either unpatched or already patched.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile


HARNESS = r"""
#undef NDEBUG
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "thermal_core.h"
#define TH_CONTROLLERS 8
#define TH_SENSORS 16
#define TSENS_STATUS(s) (0xa0 + 4 * (s))
static uintptr_t tsens[TH_CONTROLLERS] = {0x0c263000, 0x0c265000};
static bool answered[TH_CONTROLLERS * TH_SENSORS];
static unsigned mode = 1;
static bool gx_started, gx_stopped, gx_ui_online, cepheus_cooling;
static uint32_t interactive;
static uint32_t osm_arg(const char *key, uint32_t fallback) {
    assert(!strcmp(key, "a640_interactive") && fallback == 0);
    return interactive;
}
static void (*gx_stop)(void);
static void stop(void) { assert(0); }
static uint32_t status[2][16];
static unsigned reads, retries;
static bool stop_mid_scan, revoke_mid_scan;

static uint32_t rd(uintptr_t addr) {
    unsigned c = addr >= 0x0c265000;
    uintptr_t offset = addr - tsens[c];
    assert(offset >= 0xa0 && offset <= 0xdc && !(offset & 3));
    unsigned s = (offset - 0xa0) / 4;
    ++reads;
    if (stop_mid_scan && c == 1 && s == 12)
        __atomic_store_n(&gx_stopped, true, __ATOMIC_RELEASE);
    if (revoke_mid_scan && c == 1 && s == 12)
        __atomic_store_n(&gx_ui_online, false, __ATOMIC_RELEASE);
    if (c == 0 && s == 15 && retries) {
        --retries;
        return 0;
    }
    return status[c][s];
}

/* SOURCE */

static void observe(void) {
    unsigned which, silent;
    int32_t t = read_hottest(&which, &silent);
    if (gx_ui_enabled())
        gx_ui_observe(t, silent);
}

static void test_ui(void) {
    int32_t t = 0;
    mode = 2;
    status[0][15] = TSENS_VALID | 480;
    status[1][2] = TSENS_VALID | 619;
    assert(!READY() && !SAMPLE(&t) && t == TH_NONE && !reads);
    cepheus_cooling = true;
    assert(!gx_ui_enabled());
    interactive = 2;
    assert(!gx_ui_enabled());
    interactive = 1;
    cepheus_cooling = false;
    assert(!gx_ui_enabled());
    cepheus_cooling = true;
    mode = 1;
    assert(!gx_ui_enabled());
    mode = 2;
    gx_stop = stop;
    assert(!gx_ui_enabled());
    gx_stop = NULL;
    tsens[1] = 0;
    assert(!gx_ui_enabled());
    tsens[1] = 0x0c265000;
    assert(gx_ui_enabled() && !READY() && !SAMPLE(&t) && !reads);
    status[1][2] = 0;
    observe();
    assert(!READY() && !SAMPLE(&t));
    status[1][2] = TSENS_VALID | 620;
    observe();
    assert(!READY());
    status[1][2] = TSENS_VALID | 619;
    observe();
    assert(READY() && !gx_stop && !gx_started && SAMPLE(&t) && t == 619);
    status[1][2] = TSENS_VALID | 699;
    observe();
    assert(READY() && SAMPLE(&t) && t == 699);
    status[1][2] = TSENS_VALID | 700;
    assert(!SAMPLE(&t) && t == 700);
    observe();
    assert(!READY() && !SAMPLE(&t) && t == TH_NONE);
    status[1][2] = TSENS_VALID | 620;
    observe();
    assert(!READY());
    status[1][2] = TSENS_VALID | 510;
    observe();
    assert(READY() && SAMPLE(&t) && t == 510);
    status[1][2] = 0;
    assert(!SAMPLE(&t) && t == TH_NONE);
    observe();
    assert(!READY());
    status[1][2] = TSENS_VALID | 501;
    observe();
    revoke_mid_scan = true;
    assert(READY() && !SAMPLE(&t) && !READY() && t == TH_NONE);
    revoke_mid_scan = false;
    observe();
    stop_mid_scan = true;
    assert(READY() && !SAMPLE(&t) && !READY() && t == TH_NONE);
    observe();
    unsigned count = reads;
    assert(!READY() && !SAMPLE(&t) && reads == count && !gx_stop && !gx_started);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "interactive")) {
        test_ui();
        return 0;
    }
    int32_t t = 0;
    unsigned which, silent;
    status[0][15] = TSENS_VALID | 480;
    status[1][2] = TSENS_VALID | 619;
    assert(!SAMPLE(NULL) && !SAMPLE(&t) && t == TH_NONE && !reads);
    gx_stop = stop;
    t = read_hottest(&which, &silent);
    assert(t == 619 && which == 18 && gx_sample_ok(t, silent, true));
    assert(!gx_sample_ok(620, 0, true));
    assert(!SAMPLE(&t) && t == TH_NONE);
    gx_started = true;
    mode = 2;
    assert(!SAMPLE(&t));
    mode = 1;
    tsens[1] = 0;
    assert(!SAMPLE(&t));
    tsens[1] = 0x0c265000;
    assert(SAMPLE(&t) && t == 619);
    status[0][15] = TSENS_VALID | 699;
    retries = 3;
    assert(SAMPLE(&t) && t == 699 && retries == 0);
    retries = 4;
    assert(!SAMPLE(&t) && t == TH_NONE && retries == 0);
    status[0][15] = TSENS_VALID | 700;
    assert(!SAMPLE(&t) && t == 700);
    status[0][15] = TSENS_VALID | 1501;
    assert(!SAMPLE(&t) && t == TH_NONE);
    status[0][15] = UINT32_MAX;
    assert(!SAMPLE(&t) && t == TH_NONE);
    status[0][15] = TSENS_VALID | 380;
    status[1][2] = 650;  /* missing VALID */
    assert(!SAMPLE(&t) && t == TH_NONE);
    status[1][2] = TSENS_VALID | 401;
    status[1][13] = TSENS_VALID | 460;
    assert(SAMPLE(&t) && t == 460);
    status[1][13] = 0;  /* the other sensor in this bank still responds */
    assert(!SAMPLE(&t) && t == TH_NONE);
    assert(read_hottest(&which, &silent) == 401 && silent == 1);
    status[1][13] = TSENS_VALID | 460;
    stop_mid_scan = true;
    assert(!SAMPLE(&t) && t == TH_NONE);
    unsigned count = reads;
    assert(!SAMPLE(&t) && reads == count);
    return 0;
}
"""


def function(text, name):
    offset = text.index("\n" + name + "(")
    return text[text.rindex("\n", 0, offset) + 1:text.index("\n}", offset) + 2]


def test(root, variant, prefix, tmp):
    directory = Path(__file__).resolve().parent
    src = Path("drivers/board/thermal.c")
    (tmp / src).parent.mkdir(parents=True)
    shutil.copyfile(root / src, tmp / src)
    shutil.copyfile(root / src.with_name("thermal_core.h"), tmp / "thermal_core.h")
    name = prefix + "_thermal_gx_sample"
    if name not in (tmp / src).read_text():
        patch = directory / ("thermal-" + variant + ".patch")
        subprocess.run(["patch", "-s", "-F0", "-p1"], input=patch.read_bytes(), cwd=tmp, check=True)
    ready = prefix + "_thermal_ui_ready"
    if ready not in (tmp / src).read_text():
        patch = directory / ("interactive-" + variant + ".patch")
        subprocess.run(["patch", "-s", "-F0", "-p1"], input=patch.read_bytes(), cwd=tmp, check=True)
    text = (tmp / src).read_text()
    worker = function(text, "th_thread")
    assert "const bool ui_gx = gx_ui_enabled();" in worker
    assert "if (ui_gx)\n\t\t\tgx_ui_observe(t, silent);" in worker
    assert "__atomic_store_n(&gx_ui_online, false, __ATOMIC_RELEASE);" in function(text, prefix + "_thermal_quiesce")
    functions = "\n".join(function(text, fn) for fn in
                          ("read_hottest", "gx_sample_ok", ready, "gx_ui_enabled", "gx_ui_observe", name))
    code = HARNESS.replace("/* SOURCE */", functions).replace("SAMPLE(", name + "(").replace("READY(", ready + "(")
    (tmp / "model.c").write_text(code)
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                         "model.c", "-o", "model"], cwd=tmp, check=True)
    subprocess.run(["./model"], cwd=tmp, check=True)
    subprocess.run(["./model", "interactive"], cwd=tmp, check=True)
    print(variant, "diagnostic and interactive GX thermal sampling passed")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    for args, tree in zip((("common", "hakios"), ("darwin", "darwin")), sys.argv[1:]):
        with tempfile.TemporaryDirectory() as work:
            test(Path(tree), *args, Path(work))
