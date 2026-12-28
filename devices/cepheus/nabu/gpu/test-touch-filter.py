#!/usr/bin/env python3
"""Exercise the actual A640 input filter on the host. No device access.

From the project root, with the optional saved captures:
python3 devices/cepheus/nabu/gpu/test-touch-filter.py [run-directory]
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
CAPTURES = ("ui-104 ui-109 ui-117 ui-122 ui-135 ui-151 ui-174 ui-194 live "
            "ui-216 ui-230 ui-239 ui-246 ui-256").split()

# Mock mach_absolute_time units as ns. The target converts to ns before comparing.
PRE = r"""
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "input.h"

static bool boost;
static bool latency_lines(void) { return true; }
static void darwin_tl(const char *format, ...) { (void)format; }
#define hakios_tl darwin_tl
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *b) { *b = a; }
static bool PE_parse_boot_argn(const char *key, uint32_t *p, size_t size)
{
    assert(!strcmp(key, "a640_touch_boost") && size == sizeof(*p));
    *p = boost;
    return boost;
}
"""

POST = r"""
static uint64_t post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, uint64_t time)
{
    struct darwin_touch event = {time, type, finger, x, y};
    a640_touch_activity(&event);
    return darwin_touch_last;
}

int main(int argc, char **argv)
{
    boost = argc == 2 && !strcmp(argv[1], "boost");
    if (!boost) {
        assert(post(1,0,0,0,10) == 10);
        assert(post(2,0,0,0,20) == 20);
        assert(post(3,0,0,0,30) == 30);
        return 0;
    }
    /* Quick tap, rapid displacement just below 45 ms and stray MOVE. */
    assert(!post(1,0,0,0,1));
    assert(!post(3,0,0,0,10000000));
    assert(!post(1,0,100,100,10000001));
    assert(!post(2,0,9000,9000,54000000));
    assert(!post(2,0,9000,9000,55000000));
    assert(!post(3,0,1000,1000,55000001));
    assert(!post(2,0,0,0,80000000));
    /* Finger ownership, first MOVE, jitter, button, invalid slot and release. */
    assert(!post(1,1,1000,1000,90000000));
    assert(!post(2,0,700,700,100000000));
    assert(!post(2,1,700,700,150000000));
    assert(!post(2,1,5800,1191,151000000));
    assert(post(2,1,5860,1191,152000000) == 152000000);
    assert(post(3,2,100,100,155000000) == 152000000);
    assert(post(4,1,100,100,159000000) == 152000000);
    assert(post(2,99,100,100,160000000) == 152000000);
    assert(!post(3,1,5860,1191,161000000));
    /* Largest valid slot, exact 45 ms and 80-pixel vertical thresholds. */
    assert(!post(1,9,65535,0,163000000));
    assert(!post(2,9,65535,2242,168000000));
    assert(post(2,9,65535,2242,208000000) == 208000000);
    assert(!post(3,9,65535,2242,208000001));

    /* Synthetic tap with at most four pixels of drift. */
    assert(!post(1,0,32000,32000,300000000));
    assert(!post(2,0,31940,32000,400000000));
    assert(!post(2,0,31880,32000,405000000));
    assert(!post(2,0,31820,32000,410000000));
    assert(!post(2,0,31760,32000,420000000));
    assert(!post(2,0,31760,32000,450000000));
    assert(!post(2,0,32060,32000,455000000));
    assert(!post(3,0,32060,32000,465000000));

    /* Sign change and sub-threshold drift restart dwell independently. */
    assert(!post(1,2,30000,30000,500000000));
    assert(!post(2,2,30000,30672,510000000)); /* 24 px */
    assert(!post(2,2,30000,28655,555000000)); /* -48 px */
    assert(!post(2,2,30000,28655,594999999));
    assert(post(2,2,30000,28655,595000000) == 595000000);
    assert(!post(3,2,30000,28655,596000000));
    assert(!post(1,2,30000,30000,600000000));
    assert(!post(2,2,31458,30000,620000000)); /* 24 px */
    assert(!post(2,2,31397,30000,655000000)); /* 23 px */
    assert(!post(2,2,32915,30000,670000000)); /* 48 px */
    assert(!post(2,2,32854,30000,710000000)); /* 47 px */
    assert(post(2,2,32915,30000,711000000) == 711000000);
    assert(!post(3,2,32915,30000,712000000));

    unsigned type, finger, x, y;
    uint64_t us;
    while (scanf("%u %u %u %u %" SCNu64, &type, &finger, &x, &y, &us) == 5)
        printf("%" PRIu64 "\n", post(type, finger, x, y, us * 1000) / 1000);
    return 0;
}
"""


def read_events(run, captures):
    api = runpy.run_path(str(HERE / "check-bench.py"))
    raw, _ = api["joined"](run, captures)
    log = raw.decode()
    ft = api["touch"]["summarize"](log)
    if ("nabu-replay:" in log or "a640_replay=" in log or ft["rwtouch"] or ft["errors"] or not ft["ready"] or not ft["fifo_accepted_tracks"]
            or api["fps"]["MARK"].search(log) or "nabu-ui: physical-only seq=16 row=1" not in log):
        raise ValueError("Expected physical-only FTM5 capture with verified controller data")
    # The FIFO trace has a fixed cap. Use the actual posted coordinates/times
    # after checking the independent hardware marker for each DOWN and UP.
    posts = api["rows"](api["touch"]["POST"], log)
    bounds = [(k, at) for k, _, _, _, at in posts if k in (1, 3)]
    markers = api["rows"](api["fps"]["PHYSICAL"], log)
    if (not bounds or len(bounds) != len(markers)
            or any(t != k or not 0 <= at-mark <= 3000 for (k, at), (t, mark) in zip(bounds, markers))):
        raise ValueError("Missing or inconsistent physical edges")
    return posts


def expected(events, x_threshold=None, *, replay_moves=False, indexed_quiet_moves=()):
    # Independent reference for the saved series of single-finger swipes.
    result, samples, last, hint = [], [], 0, 0
    start, slot, moves, first = None, None, 0, None
    for kind, finger, x, y, at in events:
        # Only the private replay logs an explicit event index. Two already
        # active MOVE updates can land in the same integer microsecond.
        # Keep every position and the original times. Physical posts stay strict.
        coincident = (replay_moves and at == last and kind == 2 and start is not None
                      and finger == slot and hint == at and first is not None)
        # A private indexed replay can also contain adjacent quiet MOVE
        # records within a single microsecond. The caller verifies both
        # indices against the pinned trace and checks both reported hints.
        if (replay_moves and len(result) in indexed_quiet_moves and at == last and
                kind == 2 and start is not None and finger == slot and moves and first is None and not hint):
            coincident = True
        if at < last or (at == last and not coincident) or not (
                0 <= x <= 65535 and 0 <= y <= 65535 and 0 <= finger < 10):
            raise ValueError("Invalid sample coordinates or time")
        last = at
        if kind == 1 and start is None:
            start, slot, x0, y0, moves, first = at, finger, x, y, 0, None
            direction, since = [0, 0], [at, at]
        elif start is None or finger != slot:
            raise ValueError("Expected one contiguous finger track")
        elif kind == 2:
            moves += 1
            if x_threshold is not None:
                eligible = abs(x-x0) >= x_threshold or abs(y-y0) >= 192
            else:
                eligible = False
                for axis, delta in enumerate((x-x0, y-y0)):
                    distance = round(abs(delta) * (1079, 2339)[axis] / 65535)
                    sign = (1 if delta > 0 else -1) if distance >= 24 else 0
                    if sign != direction[axis]:
                        direction[axis], since[axis] = sign, at
                    if distance >= 80 or (distance >= 48 and at-since[axis] >= 40000):
                        eligible = True
            if moves >= 2 and at-start >= 45000 and eligible:
                hint = at
                if first is None:
                    first = at-start
        elif kind == 3:
            samples.append((at-start, first))
            start, hint = None, 0
        else:
            raise ValueError("Unexpected touch type or overlapping gestures")
        result.append(hint)
    if start is not None:
        raise ValueError("Missing release")
    return result, samples


def test(tree, name, events, hints):
    text = (tree / "drivers/board/input.c").read_text()
    helper = text[text.index(f"uint64_t {name}_touch_last;"):text.index("static void\ntouch_post(")]
    if "if (from_driver) {\n\t\ta640_touch_activity(t);" not in text or text.count("a640_touch_activity(t);") != 1:
        raise ValueError("Filter must be called only on the physical path")
    data = "".join(" ".join(map(str, event)) + "\n" for event in events)
    with tempfile.TemporaryDirectory() as work:
        source, binary = Path(work)/"filter.c", Path(work)/"filter"
        source.write_text(PRE + helper + POST.replace("darwin", name))
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-std=c11", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I", tree/"include/board", source, "-o", binary], check=True)
        subprocess.run([binary], check=True)
        result = subprocess.run([binary, "boost"], check=True, input=data, text=True, stdout=subprocess.PIPE)
        if list(map(int, result.stdout.split())) != hints:
            raise ValueError(f"{name}: mismatched boost timestamps")
    print(f"{name}: filter boundaries, default mode and {len(events)} replay events passed")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", nargs="?", type=Path, help="directory with the saved physical-only RX2 run")
    cli.add_argument("--captures", nargs="+", help="ordered capture folders for a different physical run")
    args = cli.parse_args()
    if args.captures and not args.run:
        cli.error("--captures requires a run directory")
    events = read_events(args.run, args.captures or CAPTURES) if args.run else []
    hints, samples = expected(events)
    if args.run and not args.captures:
        baseline = [(10786, None), (180854, 58274), (223214, 74153),
                    (420359, 135022), (189852, 64580)]
        if (expected(events, x_threshold=192)[1] != baseline + [(226248, 83411)] or
                expected(events, x_threshold=384)[1] != baseline + [(226248, 85005)] or
                [t for _, t in samples] != [None, 104221, 99793, 206693, 89079, 121259]):
            raise ValueError("Unexpected December 24 FTM5 recording")
    test(ROOT, "hakios", events, hints)
    test(Path(os.environ.get("CEPHEUS_DARWIN_SRC", ROOT/"references/cepheus-darwin-nabu")), "darwin", events, hints)
    for duration, first in samples:
        print(f"duration_us={duration} first_eligible_us={first if first is not None else 'none'}")
