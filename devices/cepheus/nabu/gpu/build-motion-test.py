#!/usr/bin/env python3
"""Build a RAM-only FTM5 regression kit with an isolated, on-device filter copy.

No phone operations. Provide an existing disposable build-mac work directory.
Only the staged input.c changes during the build. The real input path stays
intact. The private copy cannot post touches or notify the GPU worker.
"""
import argparse
import hashlib
from pathlib import Path
import runpy
import subprocess
import os

HERE = Path(__file__).resolve().parent
suite = runpy.run_path(str(HERE / "test-motion-traces.py"))
model, base = suite["model"], suite["BASE"]
original = model["ROOT"] / "references/cepheus-darwin-nabu/drivers/board/input.c"

DRIVER = r"""
static uint64_t motion_private_last;
FILTER_COPY

static void
motion_regression(void)
{
	static unsigned started;
	if (__atomic_exchange_n(&started, 1, __ATOMIC_RELAXED))
		return;

	static const struct {
		uint32_t us, expected;
		uint16_t x, y;
		uint8_t type, finger;
	} events[] = {
EVENTS
	};
	unsigned mismatches = 0, contacts = 0, quiet = 0, motion = 0;
	uint64_t first = 0;
	for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
		struct darwin_touch t = { 0 };
		t.type = events[i].type;
		t.finger = events[i].finger;
		t.x = events[i].x;
		t.y = events[i].y;
		nanoseconds_to_absolutetime((uint64_t)events[i].us * 1000, &t.time);
		motion_private_update(&t);
		uint64_t expected;
		nanoseconds_to_absolutetime((uint64_t)events[i].expected * 1000, &expected);
		uint64_t stamp = __atomic_load_n(&motion_private_last, __ATOMIC_ACQUIRE);
		if (stamp != expected)
			++mismatches;
		if (stamp && !first)
			first = stamp;
		if (t.type == DARWIN_TOUCH_UP) {
			++contacts;
			if (first)
				++motion;
			else
				++quiet;
			first = 0;
		}
	}
	darwin_tl("nabu-selftest: isolated=1 events=%u contacts=%u quiet=%u motion=%u mismatches=%u trace=TRACE_ID\n",
	    (unsigned)(sizeof(events) / sizeof(events[0])), contacts, quiet, motion, mismatches);
}
"""


def render(source):
    start = source.index("static void\na640_touch_activity(")
    end = source.index("static void\ntouch_post(", start)
    # Independent static contact slots, owner and output. Never emit a real gate.
    copy = source[start:end].replace("a640_touch_activity(", "motion_private_update(")
    copy = copy.replace("darwin_touch_last", "motion_private_last").replace("latency_lines()", "false")
    if any(key in copy for key in ("touch_post(", "darwin_touch_last", "touch_queue")):
        raise ValueError("unexpected external touch dependency")
    rows, offset = [], 1000000
    for name, captures, expected in suite["RUNS"]:
        events = model["read_events"](base / f"mi9-{name}-20261224", captures)
        shift = offset - events[0][-1]
        timeline = [(*e[:-1], e[-1] + shift) for e in events]
        hints, samples = model["expected"](timeline)
        if expected != [t is not None for _, t in samples]:
            raise ValueError(f"{name}: incorrect expected filter responses")
        for (kind, finger, x, y, us), hint in zip(timeline, hints):
            if us >= 2**32:
                raise ValueError("timeline overflow")
            rows.append(f"\t\t{{ {us}, {hint}, {x}, {y}, {kind}, {finger} }},")
        offset = timeline[-1][-1] + 1000000
    data = "\n".join(rows)
    trace = hashlib.sha256(data.encode()).hexdigest()[:16]
    block = DRIVER.replace("EVENTS", data).replace("TRACE_ID", trace).replace("FILTER_COPY", copy)
    hook = "\tif (latency_lines()) {\n\t\tdarwin_tl(\"tl: input open pid"
    if source.count(hook) != 1:
        raise ValueError("unknown touch_open hook")
    output = (source[:end] + block + "\n" + source[end:]).replace(
        hook, "\tif (a640_bench_lines() && (flags & FREAD))\n\t\tmotion_regression();\n" + hook)
    return output, trace


def build(work, out):
    staged = work / "darwin/drivers/board/input.c"
    if staged.is_symlink() or staged.samefile(original) or staged.read_bytes() != original.read_bytes():
        raise ValueError("Need a pristine disposable Darwin tree from build-mac.sh")
    text = original.read_text()
    instrumented, trace = render(text)
    print("isolated motion regression", trace, flush=True)
    try:
        staged.write_text(instrumented)
        subprocess.run(["bash", HERE.parent / "build-mac.sh", work], check=True,
                       env={**os.environ, "DCVS": "7", "KIT_OUT": str(out)})
    finally:
        if staged.read_text() == instrumented:
            staged.write_text(text)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("work", type=Path)
    cli.add_argument("out", type=Path)
    args = cli.parse_args()
    build(args.work.resolve(), args.out.resolve())
