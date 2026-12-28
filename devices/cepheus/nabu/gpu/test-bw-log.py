#!/usr/bin/env python3
"""Exercise the BW evidence parser on in-memory copies of a captured kernel log."""
from pathlib import Path
import re
import runpy
import sys

HERE = Path(__file__).resolve().parent
verify = runpy.run_path(str(HERE / "check-bw.py"))["verify_load"]


def test(path):
    log = path.read_text()
    report = verify(log, True)
    if not report["ca_loaded"] or len(report["blits"]) != 3:
        raise AssertionError("Expected a complete positive fixture")
    cases = [
        (r"nabu-bw: SH0 addr=\w+", "nabu-bw: SH0 addr=0x50000"),
        (r"sh=0x\w+ mc=0x\w+ acv=0x60000008", "sh=0x1 mc=0x2 acv=0x60000000"),
        (r"ack=0x110303", "ack=0x110304"),
        (r"rpmh=0x\w+", "rpmh=0xf01"),
        (r"vote seq=12 row=5 index=11", "vote seq=12 row=5 index=10"),
        (r"echo=0xc0041e", "echo=0xb0041e"),
        (r"blit seq=10 row=3 final_hz=\d+", "blit seq=10 row=3 final_hz=345000000"),
        (r"wrong=0", "wrong=1"),
        (r"pixels=8192 wrong=0", "pixels=8192 wrong=1"),
        (r"marker=0x424c0508", "marker=0x424c0507"),
        (r"nabu-bw: ca seq=\d+ row=5[^\n]+", ""),
        (r"(nabu-bw: ca seq=\d+ row=5 .+? )ticks=\d+", r"\g<1>ticks=0"),
        (r"(nabu-bw: ca seq=\d+ row=5 .+? )final_hz=\d+", r"\g<1>final_hz=257000000"),
        (r"(nabu-bw: ca seq=\d+ row=5 .+? )wptr=\d+", r"\g<1>wptr=8192"),
        (r"loaded=1", "loaded=0"),
    ]
    last = report["ca_windows"][-1]["end"]
    cases.extend([(fr"tl: q {last} took \d+ ", f"tl: q {last} took 999999 "),
                  (fr"user fence={last} observed={last} ", f"user fence={last} observed=0 ")])
    for pattern, bad in cases:
        damaged, changed = re.subn(pattern, bad, log, count=1)
        if changed != 1 or damaged == log:
            raise AssertionError(f"Fixture missing {pattern}")
        try:
            verify(damaged, True)
        except ValueError:
            continue
        raise AssertionError(f"Accepted corrupt record {pattern}")
    print(f"Verified completed Mi 9 load and rejected {len(cases)} damaged logs")


if __name__ == "__main__":
    test(Path(sys.argv[1]))

