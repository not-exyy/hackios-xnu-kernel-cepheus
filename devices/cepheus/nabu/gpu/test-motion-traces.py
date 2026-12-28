#!/usr/bin/env python3
"""Replay Mi 9 touch traces on both input implementations without USB."""
from pathlib import Path
import runpy
import os
import json

HERE = Path(__file__).resolve().parent
BASE = HERE.parents[3] / "build/cepheus-nabu"
model = runpy.run_path(str(HERE / "test-touch-filter.py"))
PARTS = "ui-87 ui-100 ui-108 ui-116 ui-122 ui-130 ui-141 ui-153 ui-164 ui-176 ui-184 live ui-202 ui-211 ui-220 ui-230 ui-240 ui-247 ui-254".split()
RUNS = [
    ("ftm5-bw", model["CAPTURES"], [False, True, True, True, True, True]),
    ("filter-gestures", [p for p in PARTS if p not in ("ui-100", "ui-116")], [True]),
    ("tap-slow", PARTS, [False, True]),
    ("tap-slow-xy", PARTS, [False, True, True, True]),
    ("tap-585", PARTS, [False, True]),
]


def compare():
    timeline, last, report = [], 0, []
    for name, captures, expected in RUNS:
        run = BASE / f"mi9-{name}-20261224"
        events = model["read_events"](run, captures)
        _, samples = model["expected"](events)
        _, previous = model["expected"](events, x_threshold=384)
        if [t is not None for _, t in samples] != expected:
            raise ValueError(f"{run}: missed swipe or tap promotion")
        report.append(dict(run=run.name, events=len(events),
                           duration_us=[d for d, _ in samples],
                           previous_gate_us=[t for _, t in previous],
                           motion_gate_us=[t for _, t in samples]))
        # Keep each contact's relative timing, isolate the independent boots.
        offset = last + 1000000 - events[0][-1]
        timeline.extend((*event[:-1], event[-1]+offset) for event in events)
        last = timeline[-1][-1]
    hints, _ = model["expected"](timeline)
    for tree, prefix in ((".", "hakios"), (os.environ.get("CEPHEUS_DARWIN_SRC", "references/cepheus-darwin-nabu"), "darwin")):
        model["test"](HERE.parents[2] / tree, prefix, timeline, hints)
    return report


if __name__ == "__main__":
    print(json.dumps(compare(), indent=2))
