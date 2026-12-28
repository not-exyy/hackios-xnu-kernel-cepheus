#!/usr/bin/env python3
"""Collect overlapping logs from an already running finite Mi 9 UI benchmark."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
API = runpy.run_path(str(HERE / "check-bench.py"))
require = API["require"]
SCHEDULE = (165, 183, 196, 206, 216, 226, 236, 240, 255)


def collect(run, kit):
    manifest = json.loads((kit / "manifest.json").read_bytes())
    require((kit / "manifest.json").read_bytes() == (run / "kit-manifest.json").read_bytes(),
            "Use the same kit as the running benchmark")
    require({"a640_ui_only=1", "a640_bench=1", "ufs_write=0"}.issubset(manifest["bootargs"].split()) and
            manifest.get("storage_write") is None and manifest.get("return_after_seconds") == 265,
            "Expected the isolated read-only UI benchmark")
    started = float((run / "started.txt").read_text())
    require(0 < time.time() - started < SCHEDULE[0] and (run / "live/capture.json").is_file(),
            "Start this collector immediately after the 143-second capture")
    delayed = manifest.get("ram_root", {}).get("change") == "RAM only, 22 lock screen pulls (delayed)"
    names = ["live"]
    schedule = (*SCHEDULE[:-1], 248, SCHEDULE[-1]) if delayed else SCHEDULE
    for delay in schedule:
        name = f"ui-{delay}"
        time.sleep(max(0, started + delay - time.time()))
        require(time.time() - started < 260, "Timer about to expire")
        cmd = [sys.executable, HERE.parents[1] / "capture-live.py", run / name]
        if delay < 240 or (delayed and delay < 255):
            cmd.append("--log-only")
        subprocess.run(cmd, check=True)
        names.append(name)
        if delay == 240 and not delayed:
            print("Automated gestures are over. A single physical swipe can now be checked.", flush=True)
    result = API["benchmark"](run, kit, names[-1], parts=names[:-1], report_coverage=True)
    if result["coverage"]["complete"]:
        return API["benchmark"](run, kit, names[-1], need_ui=True, parts=names[:-1], report_coverage=True)
    print("Insufficient time at 585 MHz. Saving coverage only. No full FPS comparison.")
    return result


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    opts = cli.parse_args()
    directory = opts.run.resolve()
    data = collect(directory, opts.kit.resolve())
    path = directory / "ui-255/bench.json"
    with path.open("x") as out:
        json.dump(data, out, indent=2)
        out.write("\n")
    print(path)

