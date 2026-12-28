#!/usr/bin/env python3
"""Build a one-shot, RAM-only replay of two recorded Mi 9 contacts. No USB."""
import argparse
import hashlib
import os
from pathlib import Path
import runpy
import subprocess

HERE = Path(__file__).resolve().parent
model = runpy.run_path(str(HERE / "test-touch-filter.py"))
ROOT = model["ROOT"]
SOURCE = "mi9-motion-pair-watch-slow-20261224"
CAPTURES = ("ui-47 ui-62 ui-75 ui-87 ui-100 ui-108 ui-116 ui-122 ui-130 ui-141 ui-153 ui-164 "
            "ui-176 ui-184 live ui-202 ui-211 ui-220 ui-230 ui-240 ui-247 ui-254 ui-260").split()
SHA = "17c27c6632e554d26c00045a532469df240cc5a0896a6fd6e6e0ad122c097ea3"


def pair():
    run = ROOT / "build/cepheus-nabu" / SOURCE
    events = [e for e in model["read_events"](run, CAPTURES) if 347034078 <= e[4] <= 348833423]
    raw = "".join("%d %d %d %d %d\n" % tuple(e) for e in events).encode()
    if (hashlib.sha256(raw).hexdigest() != SHA or len(events) != 80 or
            model["expected"](events)[1] != [(114092, None), (500882, 193633)]):
        raise ValueError("Unexpected recorded pair")
    return [(*e[:-1], e[-1] - events[0][-1]) for e in events]


def once(text, key, value):
    if text.count(key) != 1:
        raise ValueError("Unexpected source at " + key)
    return text.replace(key, value)


def instrument(text):
    start = text.index("static void\na640_touch_activity(")
    end = text.index("static void\ntouch_post(", start)
    copy = text[start:end].replace("a640_touch_activity(", "replay_update(")
    copy = copy.replace("darwin_touch_last", "darwin_replay_last").replace("latency_lines()", "false")
    if any(key in copy for key in ("touch_post(", "darwin_touch_last", "touch_queue")):
        raise ValueError("Unexpected filter dependency")
    rows = "\n".join(f"\t\t{{ {us}, {x}, {y}, {kind}, {finger} }}," for kind, finger, x, y, us in pair())
    block = (HERE / "pair-replay.inc").read_text()
    block = block.replace("FILTER_COPY", copy).replace("EVENT_ROWS", rows).replace("TRACE_SHA", SHA)
    text = once(text, "#include <kern/clock.h>",
                "#include <kern/clock.h>\n#include <kern/thread.h>\n#include <kern/sched_prim.h>")
    hook = "/* the program reading the queue"
    text = once(text, hook, block + "\n" + hook)
    hook = '\tif (latency_lines()) {\n\t\tdarwin_tl("tl: input open pid'
    return once(text, hook, "\tif (a640_bench_lines() && (flags & FREAD))\n\t\treplay_arm();\n" + hook)


def gpu(text):
    hook = '#include "a640-native/native-engine.h"'
    return once(text, hook, "#define darwin_touch_last darwin_replay_last\n" + hook + "\n#undef darwin_touch_last")


def display(text):
    # АВТО instead of ТАП. Keep the normal amber wait and blue stop cues.
    text = once(text, "{13,14,15,0}", "{14,21,13,17}")
    text = once(text, "{0,0,0,31,0,0,0}", "{0,0,0,31,0,0,0}, {30,17,17,30,17,17,30}")
    return once(text, "i < 3 || state == 2", "i < 3 || state != 0")


def build(work, out):
    if out.exists() or out.is_symlink():
        raise ValueError("Choose a fresh kit directory")
    patches = []
    for path, transform in [("board/input.c", instrument), ("board/adreno.c", gpu),
                            ("iokit/MiniIOMobileFramebuffer.cpp", display)]:
        staged = work / "darwin/drivers" / path
        original = ROOT / "references/cepheus-darwin-nabu/drivers" / path
        if staged.is_symlink() or staged.samefile(original) or staged.read_bytes() != original.read_bytes():
            raise ValueError("Need a pristine disposable Darwin tree from build-mac.sh")
        text = original.read_text()
        patches.append((staged, text, transform(text)))
    print("Private driver replay", SHA, flush=True)
    try:
        for staged, _, modified in patches:
            staged.write_text(modified)
        subprocess.run(["bash", HERE.parent / "build-mac.sh", work], check=True,
                       env={**os.environ, "DCVS": "7", "KIT_OUT": str(out), "A640_PAIR_SHA256": SHA})
    finally:
        for staged, text, modified in patches:
            if staged.read_text() == modified:
                staged.write_text(text)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    build(args.work.resolve(), args.out.absolute())

