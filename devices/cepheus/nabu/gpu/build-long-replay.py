#!/usr/bin/env python3
"""Build a private OpenDuet long interactive GPU replay from a disposable Darwin tree."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
base = runpy.run_path(str(HERE / "build-pair-replay.py"))
ROOT, model, pair, once = (base[k] for k in ("ROOT", "model", "pair", "once"))
SHA, SOURCE, CAPTURES = (base[k] for k in ("SHA", "SOURCE", "CAPTURES"))


def plan():
    """The schedule the replay thread and the offline checks share."""
    inc = (HERE / "long-replay.inc").read_text()
    values = dict(re.findall(r"^#define (LONG_\w+) (\d+)$", inc, re.M))
    if set(values) != {"LONG_BLOCKS", "LONG_SERIES", "LONG_LEAD_RISE", "LONG_LEAD_FALL"}:
        raise ValueError("Unexpected long replay schedule")
    blocks, series = int(values["LONG_BLOCKS"]), int(values["LONG_SERIES"])
    return dict(blocks=blocks, series=series, lead_rise=int(values["LONG_LEAD_RISE"]),
                lead_fall=int(values["LONG_LEAD_FALL"]), pairs=blocks * (series + 2))


PLAN = plan()


def instrument(text):
    # Reuse the pinned events, filter copy, timestamping and private writer.
    text = base["instrument"](text)
    start = text.index("static void\nreplay_thread(")
    end = text.index("/* the program reading the queue", start)
    worker = (HERE / "long-replay.inc").read_text().replace("TRACE_SHA", SHA)
    text = once(text, text[start:end], worker + "\n")
    text = once(text, "if (a640_bench_lines() && (flags & FREAD))", "if (flags & FREAD)")
    text = once(text, "static void\nreplay_pair(void)",
                "extern bool darwin_loader_stop_requested(void);\n"
                "extern void darwin_backlight_request_power(uint32_t value);\n"
                "static bool replay_until(uint64_t deadline);\n\n"
                "static bool\nreplay_pair(unsigned cycle, uint64_t power_off_us, unsigned block)")
    text = once(text, "\t\treplay_wait(start + offset);",
                "\t\tif (!replay_until(start + offset))\n\t\t\treturn false;\n"
                "\t\tif (power_off_us && events[i].us >= power_off_us) {\n"
                "\t\t\tpower_off_us = 0;\n"
                "\t\t\tdarwin_backlight_request_power(0);\n"
                "\t\t\tdarwin_tl(\"nabu-replay: power=0 at=%llu block=%u\\n\", replay_us(mach_absolute_time()), block);\n"
                "\t\t}")
    text = once(text, 'darwin_tl("nabu-replay: late event=%u\\n", i);\n\t\t\treturn;',
                'darwin_tl("nabu-replay: late cycle=%u event=%u\\n", cycle, i);\n\t\t\treturn false;')
    return once(text, 'end events=%u start=%llu\\n", (unsigned)count, replay_us(start));',
                'end cycle=%u events=%u start=%llu\\n", cycle, (unsigned)count, replay_us(start));\n'
                '\treturn true;')


def gpu(text):
    return once(base["gpu"](text), "#define darwin_touch_last darwin_replay_last",
                "#define V640_INTERACTIVE_REPLAY 1\n#define darwin_touch_last darwin_replay_last").replace(
                    "#undef darwin_touch_last", "#undef darwin_touch_last\n#undef V640_INTERACTIVE_REPLAY")


def backlight(text):
    # The same store and wakeup as the hw.backlight.power sysctl handler.
    marker = "/* A panel timing worker can sleep until the display is needed again. */"
    add = ("/* Private long replay only: kernel-side request like hw.backlight.power. */\n"
           "void\n"
           "darwin_backlight_request_power(uint32_t value)\n"
           "{\n"
           "\tvalue = value > 2 ? 1 : value;\n"
           "\t__atomic_store_n(&power, value, __ATOMIC_RELEASE);\n"
           "\tif (value != 0) {\n"
           "\t\tthread_wakeup(__DEVOLATILE(void *, &power));\n"
           "\t}\n"
           "\tbl_poke();\n"
           "}\n\n")
    return once(text, marker, add + marker)


def replace_stage(path, expected, data):
    # A failed write must never leave a partially changed source file.
    if path.is_symlink() or path.read_bytes() != expected:
        raise ValueError(f"Staging changed during long replay build: {path}")
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        tmp = Path(f.name)
        try:
            f.write(data)
            f.flush()
            tmp.chmod(path.stat().st_mode & 0o777)
            tmp.replace(path)
        finally:
            tmp.unlink(missing_ok=True)


def build(work, out):
    work, out = work.resolve(strict=True), out.absolute()
    if out.exists() or out.is_symlink():
        raise ValueError("Choose a fresh kit directory")
    patches = []
    for name, transform in [("input.c", instrument), ("adreno.c", gpu), ("backlight.c", backlight)]:
        staged = work / "darwin/drivers/board" / name
        ref = ROOT / "references/cepheus-darwin-nabu/drivers/board" / name
        data = ref.read_bytes()
        if (staged.resolve(strict=True) != staged or staged.samefile(ref)
                or staged.read_bytes() != data):
            raise ValueError(f"Need a pristine disposable Darwin source: {staged}")
        patches.append((staged, data, transform(data.decode()).encode()))
    env = dict(os.environ, DCVS="0", KIT_OUT=str(out), A640_INTERACTIVE_REPLAY=SHA, A640_LONG_REPLAY="1")
    env.pop("A640_PAIR_SHA256", None)
    print("Private long interactive GPU trace", SHA, PLAN, flush=True)
    with ExitStack() as cleanup:
        for staged, original, modified in patches:
            replace_stage(staged, original, modified)
            cleanup.callback(replace_stage, staged, modified, original)
        subprocess.run(["bash", HERE.parent / "build-mac.sh", work], check=True, env=env)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    build(args.work, args.out)
