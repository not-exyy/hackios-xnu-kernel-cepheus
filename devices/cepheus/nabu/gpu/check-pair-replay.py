#!/usr/bin/env python3
"""Verify a private driver replay against its original FTM5 post sequence."""
import argparse
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
src = runpy.run_path(str(HERE / "build-pair-replay.py"))
api = runpy.run_path(str(HERE / "check-bench.py"))
require = api["require"]
REPLAY_CAPTURES = src["CAPTURES"].copy()


def verify_trace(log, data, events):
    require(data.get("replay") is True and data["touch"] is None and "tl: p " not in log and
            "nabu-gate:" not in log and "nabu-ui: physical=" not in log, "Expected private replay only")
    lines = re.findall(r"^nabu-replay: (.*)$", log, re.M)
    require(len(lines) == len(events) + 3 and lines[0] == "armed trace=" + src["SHA"]
            and log.count("nabu-replay:") == len(lines), "Incomplete, duplicate or wrong replay")
    begin = re.fullmatch(r"begin at=(\d+) sample=(\d+) hot=(\d+) fifo=(\d+)", lines[1])
    end = re.fullmatch(r"end events=(\d+) start=(\d+)", lines[-1])
    require(begin and end, "Missing replay boundaries")
    now, sample, hot, fifo = map(int, begin.groups())
    count, start = map(int, end.groups())
    # This Mi 9 XNU build exposes mach_absolute_time in 24 MHz ticks.
    thresholds = re.findall(r"^ftm5: extended ui limit=512 after_ticks=(\d+)$", log, re.M)
    require(len(thresholds) == 1 and int(thresholds[0]) // 24 == fifo,
            "Replay does not match the FTM5 diagnostic start")
    require(count == len(events) and 0 < fifo <= now and 0 < sample <= now <= sample + 500000 and
            hot <= 535 and now <= start <= now + 20000, "Replay began without fresh readiness")
    actual, hints, drift = [], [], []
    for i, (line, event) in enumerate(zip(lines[2:-1], events)):
        match = re.fullmatch(r"event=(\d+) type=(\d+) at=(\d+) hint=(\d+)", line)
        require(match, "Malformed event")
        index, kind, at, hint = map(int, match.groups())
        offset = at - start - event[4]
        require(index == i and kind == event[0] and -1 <= offset <= 20001, "Bad event order or timing")
        actual.append((*event[:4], at))
        hints.append(hint)
        drift.append(offset)
    expected, contacts = src["model"]["expected"](actual, replay_moves=True)
    require(hints == expected and len(contacts) == 2, "Filter and independent model disagree")
    (tap, quiet), (swipe, first) = contacts
    tap_up, down, up = actual[4][-1], actual[5][-1], actual[-1][-1]
    require(quiet is None and 0 < tap <= 150000 and down - tap_up >= 500000 and first and
            45000 <= first < swipe and hints[-1] == 0, "Invalid tap, motion or release")
    temps = [(int(t), int(h)) for t, h in re.findall(r"tl: h at (\d+) hottest (\d+) sensor ", log)]
    before = [h for t, h in temps if 0 <= actual[0][4] - t <= 1500000]
    during = [h for t, h in temps if actual[0][4] < t < tap_up]
    after = [h for t, h in temps if 0 <= t - tap_up <= 1500000]
    bracket = before[-1:] + during + after[:1]
    require(before and after and max(bracket) < 560 and temps[-1][0] >= tap_up + 500000,
            "Quiet tap could be explained by thermal suppression or a truncated observation")
    votes = data["votes"]
    require([v["row"] for v in votes] == api["PATH"] and [v["phase"] for v in votes] == [8]*4 + [9]*4,
            "Expected one complete rise and return")
    require(all(a["event"] <= b["event"] for a, b in zip(votes[:3], votes[1:4])),
            "Out-of-order motion hints")
    require(all(v["event"] in hints and down + first <= v["event"] <= v["us"] < up and
                v["us"] - v["event"] < 250000 and v["thermal"][0] < 580 for v in votes[:4])
            and votes[0]["thermal"][0] < 560 and abs(votes[3]["hz"] - 585000000) < 1000000, "Boost not tied to qualified, active motion")
    require(all(up < v["us"] and not v["event"] for v in votes[4:]), "Unexpected falling edge")
    samples = data["samples"]
    require([s[:2] for s in samples] == [(0, 1), (8, 5)] and samples[0][2] < now and
            up <= samples[1][2] < votes[4]["us"], "Missing idle or high-clock measurement")
    rest = api["rows"](api["REST"], log)
    require(len(rest) == 1 and rest[0][0] == 9 and rest[0][2] == 24 and rest[0][3] == votes[-1]["fence"] and
            votes[-1]["us"] <= rest[0][1] <= up + 1000000, "Missing measured return to idle")
    coincident = [i for i in range(1, count) if actual[i][-1] == actual[i-1][-1]]
    require(all(actual[i][-1] == hints[i-1] == hints[i] for i in coincident),
            "Ambiguous hint at coincident moves")
    return dict(coincident_move_indices=coincident, driver_pair_585=True, live_pair_verified=False, trace_sha256=src["SHA"], events=len(actual),
                tap_us=tap, tap_boosts=0, tap_tenths=bracket, gap_us=down-tap_up, swipe_us=swipe, first_hint_us=first,
                to_585_us=votes[3]["us"]-down, before_release_us=up-votes[3]["us"],
                restored_us=votes[-1]["us"]-up, max_late_us=max(drift), ready_tenths=hot,
                measured_hz=[samples[0][3]] + [v["hz"] for v in votes],
                bw_index=[v["index"] for v in votes],
                transition_peak_tenths=max(t for v in votes for t in v["thermal"]))


def check(run, kit, captures):
    manifest = json.loads((kit / "manifest.json").read_text())
    require(manifest.get("input_replay") == dict(sha256=src["SHA"], mode="driver-only", ui_injection=False,
                                                source=src["SOURCE"], contacts=[3, 4], events=80),
            "Wrong replay metadata")
    require(captures and all(re.fullmatch(r"[a-zA-Z0-9_-]+", c) for c in captures), "Invalid capture list")
    last = json.loads((run / captures[-1] / "capture.json").read_bytes())
    require("screen.raw" in last["artifacts"] and not last.get("errors"),
            "The final capture needs a complete framebuffer and kernel log")
    data = api["benchmark"](run, kit, captures[-1], parts=captures[:-1], replay=True)
    raw, _ = api["joined"](run, captures)
    require(api["sha256"](raw).hexdigest() == data["merged_sha256"], "Capture changed")
    data["pair"] = verify_trace(raw.decode(), data, src["pair"]())
    data["observation"] = dict(through_capture=captures[-1], through_utc=last["finished_utc"],
                               physical_contacts=0, source="driver-only")
    return data


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--kit", required=True, type=Path)
    parser.add_argument("--captures", nargs="+", default=REPLAY_CAPTURES)
    args = parser.parse_args()
    print(json.dumps(check(args.run, args.kit, args.captures), indent=2))

