#!/usr/bin/env python3
"""Check an isolated replay on Mi 9 separately from any real FTM5 events."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
builder = runpy.run_path(str(HERE / "build-motion-test.py"))
api = runpy.run_path(str(HERE / "check-bench.py"))
require = api["require"]


def check(run, kit, captures):
    summary = api["benchmark"](run, kit, captures[-1], parts=captures[:-1])
    raw, _ = api["joined"](run, captures)
    log = raw.decode()
    original = builder["original"].read_text()
    instrumented, trace = builder["render"](original)
    kernel = (kit / "kernel.macho").read_bytes()
    require(hashlib.sha256(kernel).hexdigest() == summary["kernel_sha256"] and
            b"nabu-selftest: isolated=1" in kernel and b"nabu-gate: finger=" in kernel and
            f"trace={trace}".encode() in kernel, "Incorrect regression kernel")
    expected = (f"nabu-selftest: isolated=1 events=1032 contacts=15 quiet=4 motion=11 "
                f"mismatches=0 trace={trace}")
    require(log.count("nabu-selftest:") == 1 and expected in log.splitlines(),
            "Isolated regression incomplete or failed")
    start = log.index("nabu-ui: physical-only seq=16 row=1")
    stop = log.index(expected)
    require(start < stop < log.index("tl: input open pid ") and
            not re.search(r"nabu-rate:|nabu-gate:|nabu-ui: physical=|tl: p [123] ", log[start:stop]),
            "Input or transition before completion of isolated regression")
    summary["isolated_replay"] = dict(
        trace_id=trace, events=1032, contacts=15, quiet=4, swipes=11, mismatches=0,
        input_sha256=hashlib.sha256(instrumented.encode()).hexdigest(),
        log_line=expected)
    return summary


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    cli.add_argument("--captures", nargs="+", required=True)
    opt = cli.parse_args()
    print(json.dumps(check(opt.run.resolve(), opt.kit.resolve(), opt.captures), indent=2))
