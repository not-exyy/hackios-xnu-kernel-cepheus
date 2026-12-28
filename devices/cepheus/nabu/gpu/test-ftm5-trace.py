#!/usr/bin/env python3
"""Host-only test of Mi 9 FTM5 boot flags, FIFO output and touch delivery.

Run python3 cepheus/nabu/gpu/test-ftm5-trace.py from the repository root.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[4]

# Use both real decoders and report_event(). Only kernel dependencies are mocked.
PRE = r"""
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "ftm5_cepheus_report.h"

static int bench, physical;
static bool PE_parse_boot_argn(const char *key, uint32_t *value, size_t size)
{
    assert(size == sizeof(*value));
    assert(!strcmp(key, "a640_bench") || !strcmp(key, "a640_physical"));
    int arg = !strcmp(key, "a640_bench") ? bench : physical;
    if (arg < 0) return false;
    *value = (uint32_t)arg;
    return true;
}

static struct ftm5_cepheus_slots slots;
static unsigned reports_logged, fifo_nonempty, posts, contacts, early, ui;
static unsigned sensing_on_count, sensing_echo;
static bool checking_sensing;
static struct { bool live; unsigned samples; } raw_frame;
static struct { unsigned next; } matrix, self_frame;
static uint64_t now;
static uint64_t mach_absolute_time(void) { return now; }
static void release_contacts(void) { assert(0); }
static void darwin_touch_post(unsigned type, unsigned id, unsigned x, unsigned y)
{
    assert(id == 0 && type == (posts ? FTM5_TOUCH_MOVE : FTM5_TOUCH_DOWN));
    assert(x <= UINT16_MAX && y <= UINT16_MAX);
    posts++;
}
static void say(const char *format, ...)
{
    char line[400], expected[400];
    va_list ap;
    va_start(ap, format);
    int len = vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    assert(len > 0 && (size_t)len < sizeof(line));
    if (!strncmp(line, "ftm5: contact ", 14)) {
        contacts++;
        return;
    }
    unsigned n = now ? ++ui : ++early;
    snprintf(expected, sizeof(expected),
             "ftm5: fifo %s %u pending=0: 23 01 %02x %02x 00 00 00 00\n",
             now ? "ui" : "early", n, n & 255, n >> 8);
    assert(!strcmp(line, expected));
}
"""

POST = r"""
_Static_assert(sizeof(fifo_trace_limit) >= 4 && sizeof(fifo_trace_late) >= 4, "trace width");
_Static_assert(UINT_MAX >= 512, "unsigned FIFO count");

int main(void)
{
    const uint32_t requests[] = {0, 1, 96, 128, 129, 511, 512, 513, UINT32_MAX};
    for (bench = -1; bench <= 2; ++bench) {
        for (physical = -1; physical <= 2; ++physical) {
            uint32_t limit = bench == 1 && physical == 1 ? 512 : 128;
            for (unsigned i = 0; i < sizeof(requests)/sizeof(requests[0]); ++i) {
                uint32_t expected = requests[i] < limit ? requests[i] : limit;
                fifo_trace_limit = ftm5_ui_trace_limit(requests[i]);
                assert(fifo_trace_limit == expected);
                slots = (struct ftm5_cepheus_slots){0};
                fifo_trace_early = fifo_trace_late = reports_logged = 0;
                posts = contacts = early = ui = 0;
                fifo_trace_after = 1;
                for (now = 0; now <= 1; ++now) {
                    for (unsigned n = 1; n <= 520; ++n) {
                        uint8_t packet[8] = {0x23, 1, n & 255, n >> 8};
                        assert(report_event(packet));
                    }
                }
                assert(early == (expected ? 16u : 0u) && early == fifo_trace_early);
                assert(ui == expected && ui == fifo_trace_late);
                assert(posts == 1040 && contacts == 24 && fifo_trace_empty == 0);
            }
        }
    }
    return 0;
}
"""


def test(board, prefix):
    text = (board / "ftm5_cepheus.c").read_text()
    init = text[text.index(f"void\n{prefix}_ftm5_cepheus_init(void)"):]
    if ('PE_parse_boot_argn("ftm5_trace", &fifo_trace_limit, sizeof(fifo_trace_limit));' not in init
            or "fifo_trace_limit = ftm5_ui_trace_limit(fifo_trace_limit);" not in init
            or "clock_interval_to_deadline(90, NSEC_PER_SEC, &fifo_trace_after);" not in init):
        raise ValueError(f"{prefix}: invalid trace initialization")
    policy = text[text.index("static uint32_t\nftm5_ui_trace_limit("):text.index("static uint32_t fifo_poll_ms;")]
    report = text[text.index("static bool\nreport_event("):text.index("static bool\nreport_read_failed(")]
    code = PRE.replace("darwin_touch_post", prefix + "_touch_post") + policy + report + POST
    with tempfile.TemporaryDirectory() as work:
        binary = Path(work) / "trace"
        subprocess.run(["cc", "-x", "c", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", board, "-", "-o", binary], input=code, text=True, check=True)
        subprocess.run([binary], check=True)
    print(f"{prefix}: 144 flag/limit combinations, all 512 UI records, 16 early, 24 contact lines, no lost posts")


if __name__ == "__main__":
    test(ROOT / "drivers/board", "hakios")
    test(ROOT / "references/cepheus-darwin-nabu/drivers/board", "darwin")
