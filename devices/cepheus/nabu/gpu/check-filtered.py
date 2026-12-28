#!/usr/bin/env python3
"""Check real Mi 9 contacts against the motion gate and measured GMU votes."""
import argparse
import json
from pathlib import Path
import runpy
import re

HERE = Path(__file__).resolve().parent
api = runpy.run_path(str(HERE / "check-bench.py"))
model = runpy.run_path(str(HERE / "test-touch-filter.py"))
require = api["require"]
LEGACY_X = {
    "cb7dca7cda3e19508486afb383961a8cc7a923248a74651e484c549f6657b577": 192,
    "b7458e6865b929797b24fbb2e270084d48ec09937472d2c3e19bcdfb8f49ae84": 384,
}
GATE = re.compile(r"^nabu-gate: finger=(\d+) up=(\d+) first=(\d+)$", re.M)


def paired(contacts):
    """Match separate controls in time order, without counting a late boost."""
    quiet = None
    for i, contact in enumerate(contacts):
        if contact["quiet_tap_confirmed"]:
            quiet = i
        elif quiet is not None and contact["swipe_confirmed"]:
            return dict(tap=quiet + 1, swipe=i + 1, active_585=contact["active_585"])
    return None


def strict_pair_585(contacts, driver_gates_verified):
    """Only adjacent, fully accepted contacts with on-device gate evidence."""
    if driver_gates_verified:
        for i, (tap, swipe) in enumerate(zip(contacts, contacts[1:]), start=1):
            if (tap["quiet_tap_confirmed"] and tap["fifo_accepted"] and
                    swipe["swipe_confirmed"] and swipe["fifo_accepted"] and swipe["active_585"]
                    and swipe["before_up_585_us"] is not None and swipe["before_up_585_us"] > 0):
                return dict(tap=i, swipe=i + 1, active_585=True)
    return None


def check(run, kit, captures):
    out = api["benchmark"](run, kit, captures[-1], parts=captures[:-1])
    raw, _ = api["joined"](run, captures)
    log = raw.decode()
    ft = api["touch"]["summarize"](log)
    out["fifo_ui_limit"] = ft["fifo"]["ui_limit"]
    out["fifo_ui_records"] = ft["fifo"]["ui"]
    out["interleaved_moves"] = ft["interleaved_moves"]
    out["fifo_tracks"] = ft["fifo_tracks"]
    if not ft["errors"] and ft["ready"] and not ft["rwtouch"] and not ft["fifo"]["pointer_packets"] and not api["rows"](api["touch"]["POST"], log):
        raise ValueError(f'No physical contacts recorded (FTM5 UI packets: {out["fifo_ui_records"]}/{out["fifo_ui_limit"]})')
    events = model["read_events"](run, captures)
    return analyze(log, out, ft, events)


def validate_votes(log, votes):
    """Match the physical ramp/return to the worker's completion records."""
    row = 1
    returns = []
    for seq, vote in enumerate(votes, start=17):
        step = vote["row"] - row
        require(vote["seq"] == seq and abs(step) == 1 and
                vote["phase"] == (8 if step > 0 else 9), "Unexpected physical vote sequence")
        row = vote["row"]
        if row == 1:
            returns.append(vote)
    rests = api["rows"](api["REST"], log)
    require(len(returns) == len(rests), "Missing or extra physical return")
    for vote, (phase, at, seq, fence, _) in zip(returns, rests):
        require(phase == vote["phase"] and seq == vote["seq"] and
                at >= vote["us"] and fence == vote["fence"], "Inconsistent physical return")


def validate_gates(log, events, samples):
    """One exact driver decision per contact, including rejected taps."""
    starts = [(finger, at) for kind, finger, _, _, at in events if kind == 1]
    expected = [(finger, at + duration, 0 if first is None else at + first)
                for (finger, at), (duration, first) in zip(starts, samples)]
    require(len(starts) == len(samples) == log.count("nabu-gate:") and
            api["rows"](GATE, log) == expected, "Missing or inconsistent physical gate")


def analyze(log, out, ft, events):
    """Correlate the verified input records with the measured clock cycles."""
    # Use the gate from the captured kernel. Keep the strict tap limit independent.
    legacy = LEGACY_X.get(out.get("kernel_sha256"))
    if legacy is not None:
        hints, samples = model["expected"](events, x_threshold=legacy)
    else:
        hints, samples = model["expected"](events)
        validate_gates(log, events, samples)
    out["driver_gates_verified"] = legacy is None
    require(not out["touch"]["open_cycle"] and not ft["errors"], "Open vote or controller fault")
    validate_votes(log, out["votes"])
    gates = {t for t in hints if t}
    rises = [v for v in out["votes"] if v["phase"] == 8]
    require(all(v["event"] in gates for v in rises), "Promotion without eligible MOVE")
    edges = [e[-1] for e in events if e[0] == 1]
    temperatures = [(int(t), int(h)) for t, h in re.findall(r"tl: h at (\d+) hottest (\d+) sensor ", log)]
    reports = []
    ready = re.search(r"nabu-ui: physical-only seq=16 row=1 at=(\d+)", log)
    require(ready is not None, "Missing physical start timestamp")
    cycles = out["touch"]["cycles"]
    for i, (start, (duration, eligible)) in enumerate(zip(edges, samples)):
        end = start+duration
        points = [(x, y) for kind, _, x, y, t in events if start <= t <= end and kind != 3]
        drift = [max(abs(pt[axis] - points[0][axis]) for pt in points) for axis in (0, 1)]
        # FTM5 maps both axes to integers in [0, 65535]. Round back to pixels.
        pixels = [(d * span + 32767) // 65535 for d, span in zip(drift, (1079, 2339))]
        limit = min(end+500000, edges[i+1] if i+1 < len(edges) else end+500000)
        # The beginning and end alone cannot prove the whole path. Each
        # posted sample (including UP) must have a decoded controller packet.
        track = next((t for t in ft["fifo_accepted_tracks"] if t["down"]["posted_us"] == start and
                      t["up"]["posted_us"] == end and t["posted_events"] == len(points) + 1), None)
        before = [(at, hot) for at,hot in temperatures if 0 <= start-at <= 1500000]
        after = [(at, hot) for at,hot in temperatures if 0 <= at-end <= 1500000]
        during = [(at, hot) for at, hot in temperatures if start < at < end]
        thermal = [p[1] for p in (before[-1:] + during + after[:1])]
        prior = [v for v in out["votes"] if v["us"] < start]
        row = prior[-1]["row"] if prior else 1
        count = sum(v["row"] == 1 for v in prior)
        changes = [v for v in rises if start <= v["us"] < limit]
        if eligible is None:
            require(not any(start <= v["event"] <= end for v in rises), "Rejected contact triggered a vote")
        quiet = (start > int(ready[1]) and eligible is None and not changes and row == 1 and
                 count < 3 and limit == end+500000 and temperatures[-1][0] >= limit and
                 (not prior or start-prior[-1]["us"] > 300000) and bool(track) and
                 bool(before and after) and 0 <= min(thermal) and max(thermal) < 560)
        strict = quiet and duration <= 150000 and drift[0] < (legacy or 384) and drift[1] < 192
        drift_control = quiet and not strict and duration <= 250000 and 0 < max(pixels) <= 64
        measured = [v for v in changes if start <= v["event"] <= v["us"] <= end]
        cycle = next((c for c in cycles if c["verified"] and c["returned"] and
                      c["start_us"] == start and c["end_us"] == end), None)
        swipe = bool(track and cycle and eligible is not None and measured and
                     all(start+eligible <= v["event"] <= v["us"] for v in measured) and
                     end < cycle["returned_us"] and
                     [v["hz"] for v in measured] == cycle["active_hz"])
        # A vote timestamp equal to UP does not prove a pre-release measurement.
        high = next((v for v in measured if v["row"] == 5), None)
        reports.append(dict(down_us=start, duration_us=duration, first_eligible_us=eligible,
                            before_up_585_us=end - high["us"] if high else None,
                            max_delta_xy=drift, max_delta_px=pixels, moves=len(points)-1,
                            swipe_confirmed=swipe, active_585=swipe and cycle["active_585"],
                            latency_us=[v["us"]-start for v in measured],
                            return_after_up_us=cycle["returned_us"]-end if cycle else None,
                            fifo_accepted=bool(track), thermal_bracket_tenths=thermal,
                            measured_hz=[v["hz"] for v in measured],
                            quiet_tap_confirmed=strict, quiet_drift_confirmed=drift_control))
    out["contacts"] = reports
    out["cool_tap_control"] = any(t["quiet_tap_confirmed"] for t in reports)
    out["cool_drift_control"] = any(t["quiet_drift_confirmed"] for t in reports)
    out["verified_pair"] = paired(reports)
    out["strict_pair_585"] = strict_pair_585(reports, out["driver_gates_verified"])
    return out


def main(argv=None):
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    cli.add_argument("--captures", nargs="+", required=True)
    cli.add_argument("--require-pair", action="store_true",
                     help="Fail unless a quiet tap precedes a FIFO-verified boosted swipe and return")
    cli.add_argument("--require-pair-585", action="store_true",
                     help="Require adjacent tap and 585 MHz swipe with complete FIFO and driver gates")
    opt = cli.parse_args(argv)
    try:
        results = check(opt.run.resolve(), opt.kit.resolve(), opt.captures)
    except ValueError as exc:
        cli.error(str(exc))
    print(json.dumps(results, indent=2))
    if opt.require_pair and not results["verified_pair"]:
        cli.error("No verified quiet tap followed by a boosted swipe and return")
    if opt.require_pair_585 and not results["strict_pair_585"]:
        cli.error("No verified quiet tap immediately followed by a 585 MHz swipe")


if __name__ == "__main__":
    main()
