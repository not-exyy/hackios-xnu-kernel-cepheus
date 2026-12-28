#!/usr/bin/env python3
"""Measure a zoom selector release to new-port delivery in the host clock domain."""
import argparse
import json
from pathlib import Path
import re

PULSE = re.compile(r"tl: p 3 0 (\d+) (\d+) at (\d+)")
LENS = re.compile(r"camera: cepheus: lens sensor=(\d+) event=(start|stop|raw|first|next) us=(\d+)")
LABELS = {1: "IMX586", 2: "IMX481"}


def report(logs):
    # RX2 snapshots overlap. A release must have a matching opposite stop,
    # new start, full RAW read and successful callback, in that exact order.
    touches, events = set(), set()
    for log in logs:
        if "panic(cpu" in log:
            raise ValueError("kernel panic")
        for x, y, at in PULSE.findall(log):
            x, y = int(x) / 65535, int(y) / 65535
            if abs(y - 0.726) < 0.002 and min(abs(x - m) for m in (0.399, 0.446, 0.554, 0.601)) < 0.002:
                touches.add((int(at), 2 if x < .5 else 1))
        for port, kind, at in LENS.findall(log):
            events.add((int(at), int(port), kind))
    ordered = sorted(events)
    results = []
    for up, target in sorted(touches):
        source = 3 - target
        row = dict(release_us=up, previous=LABELS[source], target=LABELS[target], complete=False)
        results.append(row)
        until = min([u for u, _ in touches if u > up] + [up + 5000000])
        sequence = [(t, p, k) for t, p, k in ordered if up <= t < until]
        steps = [(source, "stop"), (target, "start"), (target, "raw"), (target, "first")]
        changes = [(t, p, k) for t, p, k in sequence if k != "next"]
        if [(p, k) for _, p, k in changes[:4]] != steps:
            continue
        stop, start, raw, first = (t for t, _, _ in changes[:4])
        more = []
        for t, p, k in sequence:
            if t > first:
                if p != target or k != "next":
                    break
                more.append(t)
        times = [first] + more
        row.update(complete=len(more) >= 4, release_to_stop_ms=(stop-up)/1000,
                   close_to_start_ms=(start-stop)/1000, start_to_raw_ms=(raw-start)/1000,
                   raw_to_first_ms=(first-raw)/1000, stop_to_first_ms=(first-stop)/1000,
                   release_to_first_ms=(first-up)/1000,
                   next_intervals_ms=[(b-a)/1000 for a,b in zip(times,times[1:])])
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--round-trip", action="store_true")
    args = parser.parse_args()
    rows = report(p.read_text(errors="replace") for p in args.directory.glob("camera-*/kernel.log"))
    print(json.dumps(rows, indent=2))
    if not rows or not all(r["complete"] for r in rows):
        parser.error("Incomplete lens switch evidence")
    if args.round_trip and [r["target"] for r in rows] != ["IMX481", "IMX586"]:
        parser.error("Expected wide to ultrawide and back")
