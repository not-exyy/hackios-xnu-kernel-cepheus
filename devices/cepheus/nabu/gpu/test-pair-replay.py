#!/usr/bin/env python3
"""Offline negative checks on unmodified and tampered automatic measurements."""
import argparse
from copy import deepcopy
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
checker = runpy.run_path(str(HERE / "check-pair-replay.py"))
src = checker["src"]


def test(run, kit, captures):
    # Resolution ties are allowed only after the driver has accepted motion
    # and only on a replay timeline with an explicit event order.
    expected = src["model"]["expected"]
    active = [(1, 0, 0, 0, 10), (2, 0, 9000, 0, 60000),
              (2, 0, 9000, 0, 61000), (2, 0, 9900, 0, 61000), (3, 0, 9900, 0, 68000)]
    assert expected(active, replay_moves=True)[0] == [0, 0, 61000, 61000, 0]
    for sequence, allow in [(active, False), (active[:2]+[active[1]]+active[2:], True),
                            (active[:-1]+[(3, 0, 9900, 0, 61000)], True),
                            (active[:3]+[(2, 0, 9900, 0, 60999)]+active[-1:], True)]:
        try:
            expected(sequence, replay_moves=allow)
        except ValueError:
            continue
        raise AssertionError("Invalid timestamp was accepted")
    data = checker["check"](run, kit, captures)
    raw, _ = checker["api"]["joined"](run, captures)
    log = raw.decode()
    trace = src["pair"]()
    cases = [(r"armed trace=\w+", "armed trace=wrong"),
             (r"^nabu-replay: event=1 .*\n", ""),
             (r"event=2 type=2", "event=3 type=2"),
             (r"event=4 type=3", "event=4 type=2"),
             (r"event=1 type=2 at=(\d+) hint=0", r"event=1 type=2 at=\1 hint=1"),
             (r"event=79 type=3 at=(\d+) hint=0", r"event=79 type=3 at=\1 hint=1"),
             (r"(nabu-replay: begin at=\d+ sample=)\d+", r"\g<1>1"),
             (r"(nabu-replay: begin .* hot=)\d+", r"\g<1>536"),
             (r"tl: h at (\d+) hottest \d+", r"tl: h at \1 hottest 560"),
             (r"after_ticks=\d+", "after_ticks=1"),
             (r"nabu-rest: phase=9", "nabu-rest: phase=3")]
    bad = [re.sub(pattern, replacement, log, flags=re.M) for pattern, replacement in cases]
    assert all(value != log for value in bad)
    bad.extend([log + "\nnabu-replay: late event=41\n", log + "\ntl: p 1 0 0 0 at 55\n"])
    count = 0

    def reject(text, report):
        nonlocal count
        try:
            checker["verify_trace"](text, report, trace)
        except ValueError:
            count += 1
        else:
            raise AssertionError(f"Corruption {count + 1} was accepted")

    for text in bad:
        reject(text, data)
    up = int(re.search(r"event=79 type=3 at=(\d+)", log)[1])
    changed = deepcopy(data)
    changed["votes"][2]["event"] = changed["votes"][0]["event"]
    reject(log, changed)
    for index, key, value in [(0, "event", 1), (0, "thermal", [560, 560]), (3, "hz", 499200000),
                              (3, "us", up + 1), (4, "us", up - 1), (7, "row", 2)]:
        changed = deepcopy(data)
        changed["votes"][index][key] = value
        reject(log, changed)
    try:
        runpy.run_path(str(HERE / "check-filtered.py"))["check"](run, kit, captures)
    except ValueError as exc:
        if "Unexpected input replay" not in str(exc):
            raise
    else:
        raise AssertionError("A replay was accepted as physical input")
    print(f"Verified one driver-only pair, rejected {count} corruptions and physical misclassification")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    cli.add_argument("--captures", nargs="+", default=checker["REPLAY_CAPTURES"])
    args = cli.parse_args()
    test(args.run, args.kit, args.captures)

