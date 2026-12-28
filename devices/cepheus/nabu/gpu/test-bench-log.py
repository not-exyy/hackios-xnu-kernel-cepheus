#!/usr/bin/env python3
"""Exercise the sustained-load evidence checks using a local phone capture."""
from pathlib import Path
import runpy
import argparse
import json
import re

helpers = runpy.run_path(str(Path(__file__).with_name("check-bench.py")))


def verify(log, extended=False):
    _, votes, samples = helpers["clocks"](log)
    return helpers["stress"](log, votes, samples, extended)


def test(log, extended=False):
    verify(log, extended)
    cases = [(r"(nabu-soak: row=5 us=)\d+", "1"),
             (r"(nabu-soak: row=5 .*?batches=)\d+", "0"),
             (r"(nabu-soak: row=5 .*?reps=)\d+", "255"),
             (r"(nabu-soak: row=5 .*?ticks=)\d+", "0"),
             (r"(nabu-soak: row=5 .*?hot=)\d+", "580"),
             (r"(nabu-soak: row=5 .*?ptr=)\d+", "8192"),
             (r"(nabu-soak: row=5 .*?reason=)\d+", "1"),
             (r"(nabu-sample: phase=2 .*?hz=)\d+", "345000000"),
             (r"(nabu-bw: vote seq=20 row=5 index=)\d+", "10"),
             (r"(nabu-rate: phase=1 seq=20 row=)\d+", "4"),
             (r"(load seq=20 row=5 ack=)\w+", "0x0"),
             (r"(load seq=20 row=5 .*?verdict=)\d+", "1")]
    for pattern, bad in cases:
        damaged, n = re.subn(pattern, lambda m: m[1]+bad, log, count=1)
        if not n or damaged == log:
            raise AssertionError(f"Bad fixture: {pattern}")
        try:
            verify(damaged, extended)
        except ValueError:
            continue
        raise AssertionError(f"Accepted {pattern}")
    print(f"Verified A640 load and rejected {len(cases)} corrupted records")
    test_sustained()


def test_sustained():
    """Model the extended worker without modifying phone captures."""
    votes = [dict(row=row, phase=1 if i < 4 else 3, fence=0, thermal=[510, 520],
                  us=(3100000 if i < 4 else 183500000)+i*42000, hz=helpers["rates"][row])
             for i, row in enumerate(helpers["PATH"])]
    lines = ["nabu-sample: phase=0 row=1 at=1000000 hz=257000000 hot=450 fence=0",
             "nabu-sample: phase=0 row=1 at=3015000 hz=257000000 hot=470 fence=0",
             "nabu-soak: row=1 us=2000000 batches=1221 reps=256 ticks=30899014 hot=475 ptr=6400 done=1 reason=0",
             "nabu-sample: phase=2 row=5 at=3300000 hz=585000000 hot=510 fence=0"]
    bins = [0]*4
    for i in range(1, 37):
        stage = (i-1)//9
        bins[stage] += (5000, 4000, 2000, 450)[stage]
        us = 5000000*i if i < 36 else 180000032
        hot = 510+stage*20
        batches = sum(bins)
        ptr = (6400+batches*1036) % 8192
        lines += [f"nabu-sample: phase=2 row=5 at={us+3315000} hz=585000001 hot={hot} fence=0",
                  f"nabu-pace: us={us} stage={stage} hot={hot} bins={','.join(map(str, bins))}",
                  f"nabu-soak: row=5 us={us} batches={batches} reps=256 ticks={12000*batches} "
                  f"hot={hot} ptr={ptr} done={int(i == 36)} reason=0"]
    lines.append("nabu-rest: phase=3 at=183795000 seq=24 fence=0 hot=568")
    log = "\n".join(lines)
    def check(s, steps=votes):
        return helpers["stress"](s, steps, helpers["rows"](helpers["SAMPLE"], s), True)[1]
    high = check(log)
    assert high["stop"] == "time" and high["elapsed_us"] == 180000032
    assert high["pacing"]["stage_batches"] == bins and len(high["pacing"]["blocks"]) == 36
    corrupt = [("180000032", "179999999"), ("180000032", "180100000"),
               ("stage=0", "stage=4"), ("bins=5000,0", "bins=4999,0"),
               ("bins=10000,0", "bins=4999,5001"), ("nabu-pace: us=5000000", "nabu-pace: us=5000001"),
               ("nabu-pace:", "missing:"), ("hot=510 bins=", "hot=511 bins="),
               ("at=183795000", "at=1"), ("seq=24", "seq=23"), ("seq=24 fence=0", "seq=24 fence=1"),
               ("phase=2 row=5 at=3300000 hz=585000000 hot=510 fence=0",
                "phase=2 row=5 at=3300000 hz=585000000 hot=510 fence=1"),
               ("done=1 reason=0", "done=1 reason=2"), ("hot=570 ptr=", "hot=580 ptr=")]
    for old, new in corrupt:
        damaged = log.replace(old, new)
        if damaged == log:
            raise AssertionError(f"Bad fixture: {old}")
        try:
            check(damaged)
        except ValueError:
            continue
        raise AssertionError(f"Accepted {new}")
    try:
        check(log, votes[:-1]+[dict(votes[-1], fence=1)])
    except ValueError:
        pass
    else:
        raise AssertionError("Accepted client during return")
    print(f"Verified 180 s pacing model and rejected {len(corrupt)+1} damaged traces")


def physical(run):
    report = json.loads((run/"ui-256/physical.json").read_bytes())
    raw, _ = helpers["joined"](run, [entry["capture"] for entry in report["captures"]])
    log = raw.decode()
    _, votes, _ = helpers["clocks"](log, True)
    def check(s):
        ft = helpers["touch"]["summarize"](s)
        return helpers["gesture_evidence"](s, votes, ft, True)
    proof = check(log)
    assert proof["verified"] and proof["verified_585"] and not proof["full_fifo_585"]
    prefix = proof["fifo_prefix_clock"]
    assert prefix["fifo_range"] == [67, 96] and prefix["latency_us"] == 146689
    for old in ("ftm5: fifo ui 67 ", "ftm5: fifo ui 84 ", "ftm5: fifo ui 96 ",
                "nabu-ui: physical=1 at=256629913", "nabu-ui: physical=3 at=257050273",
                "tl: i 3 posted 257050294", "ftm5_trace=96"):
        damaged = log.replace(old, "missing")
        assert damaged != log and not check(damaged)["verified_585"], old
    print("Verified 585 MHz inside a hardware contact and rejected 7 corrupted traces")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("source", type=Path)
    modes = cli.add_mutually_exclusive_group()
    modes.add_argument("--physical", action="store_true", help="use the December 24 Mi 9 FTM5 capture directory")
    modes.add_argument("--extended", action="store_true", help="use a 180-second kernel.log")
    args = cli.parse_args()
    if args.physical:
        physical(args.source)
    else:
        test(args.source.read_text(), args.extended)

