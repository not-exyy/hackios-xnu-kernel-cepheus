#!/usr/bin/env python3
"""Build a private OpenDuet interactive GPU replay from a disposable Darwin tree."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
base = runpy.run_path(str(HERE / "build-pair-replay.py"))
ROOT, model, pair, once = (base[k] for k in ("ROOT", "model", "pair", "once"))
SHA, SOURCE, CAPTURES = (base[k] for k in ("SHA", "SOURCE", "CAPTURES"))


def instrument(text):
    # Reuse the pinned events, filter copy, timestamping and private writer.
    text = base["instrument"](text)
    start = text.index("static void\nreplay_thread(")
    end = text.index("/* the program reading the queue", start)
    worker = (HERE / "interactive-replay.inc").read_text().replace("TRACE_SHA", SHA)
    text = once(text, text[start:end], worker + "\n")
    text = once(text, "if (a640_bench_lines() && (flags & FREAD))", "if (flags & FREAD)")
    text = once(text, "static void\nreplay_pair(void)",
                "extern bool darwin_loader_stop_requested(void);\n"
                "static bool replay_until(uint64_t deadline);\n\n"
                "static bool\nreplay_pair(unsigned cycle)")
    text = once(text, "\t\treplay_wait(start + offset);",
                "\t\tif (!replay_until(start + offset))\n\t\t\treturn false;")
    text = once(text, 'darwin_tl("nabu-replay: late event=%u\\n", i);\n\t\t\treturn;',
                'darwin_tl("nabu-replay: late cycle=%u event=%u\\n", cycle, i);\n\t\t\treturn false;')
    return once(text, 'end events=%u start=%llu\\n", (unsigned)count, replay_us(start));',
                'end cycle=%u events=%u start=%llu\\n", cycle, (unsigned)count, replay_us(start));\n'
                '\treturn true;')


def gpu(text):
    return once(base["gpu"](text), "#define darwin_touch_last darwin_replay_last",
                "#define V640_INTERACTIVE_REPLAY 1\n#define darwin_touch_last darwin_replay_last").replace(
                    "#undef darwin_touch_last", "#undef darwin_touch_last\n#undef V640_INTERACTIVE_REPLAY")


def replace_stage(path, expected, data):
    # A failed write must never leave a partially changed source file.
    if path.is_symlink() or path.read_bytes() != expected:
        raise ValueError(f"Staging changed during replay build: {path}")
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
    for name, transform in [("input.c", instrument), ("adreno.c", gpu)]:
        staged = work / "darwin/drivers/board" / name
        ref = ROOT / "references/cepheus-darwin-nabu/drivers/board" / name
        data = ref.read_bytes()
        if (staged.resolve(strict=True) != staged or staged.samefile(ref)
                or staged.read_bytes() != data):
            raise ValueError(f"Need a pristine disposable Darwin source: {staged}")
        patches.append((staged, data, transform(data.decode()).encode()))
    env = dict(os.environ, DCVS="0", KIT_OUT=str(out), A640_INTERACTIVE_REPLAY=SHA)
    env.pop("A640_PAIR_SHA256", None)
    print("Private interactive GPU trace", SHA, flush=True)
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
