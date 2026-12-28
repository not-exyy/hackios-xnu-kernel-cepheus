#!/usr/bin/env python3
"""Verify the finite A640/FTM5 RAM benchmark and its actual clocks."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
bw = runpy.run_path(str(HERE / "check-bw.py"))
dcvs, require = bw["dcvs"], bw["require"]
rates, indices, ib = bw["HZ"], bw["BW"], bw["IB"]
fps = runpy.run_path(str(HERE / "measure-fps.py"))
touch = runpy.run_path(str(HERE / "check-touch.py"))
proofs = runpy.run_path(str(HERE.parents[1] / "a640/result.py"))
PATH = [2, 3, 4, 5, 4, 3, 2, 1]
VOTE = re.compile(r"nabu-bw: vote seq=(\d+) row=(\d+) index=(\d+) ib_kbps=(\d+)")
RATE = re.compile(r"nabu-rate: phase=(\d+) seq=(\d+) row=(\d+) at=(\d+) event=(\d+) fence=(\d+)")
SAMPLE = re.compile(r"nabu-sample: phase=(\d+) row=(\d+) at=(\d+) hz=(\d+) hot=(\d+) fence=(\d+)")
SOAK = re.compile(r"nabu-soak: row=(\d+) us=(\d+) batches=(\d+) reps=(\d+) ticks=(\d+) hot=(\d+) "
                  r"ptr=(\d+) done=(\d+) reason=(\d+)")
REST = re.compile(r"nabu-rest: phase=(\d+) at=(\d+) seq=(\d+) fence=(\d+) hot=(\d+)")
PACE = re.compile(r"nabu-pace: us=(\d+) stage=(\d+) hot=(\d+) bins=(\d+),(\d+),(\d+),(\d+)\b")


def rows(regex, log):
    return [tuple(map(int, row)) for row in regex.findall(log)]


def clocks(log, allow_short=False):
    require(not re.search(r"nabu-(?:soak|bw|dcvs): (?:aborted|deadline|HFI rejected)|panic\(cpu|thermal: GX diagnostic stop", log),
            "Failed GPU session")
    main = log.find("nabu-dcvs: load seq=17 ")
    if main < 0:
        require(allow_short, "No runtime transition recorded")
        main = len(log)
    cold = bw["verify_load"](log[:main], False)
    steps = dcvs["VOTE"].findall(log[main:])
    bus, marks = rows(VOTE, log[main:]), rows(RATE, log)
    require(len(steps) == len(marks) == len(bus) and (0 if allow_short else 8) <= len(steps) <= 24, "Missing HFI record")
    votes = []
    prev = 1
    for i, (step, vote, mark) in enumerate(zip(steps, bus, marks)):
        mode, seq, row, ack, echo, verdict, hz, before, after = step
        row, hz, seq = int(row), int(hz), int(seq)
        phase, serial, level, at, event, fence = mark
        require(mode == "load" and seq == i + 17 == serial and row == level and 1 <= row <= 5 and
                abs(row - prev) == 1 and int(ack, 0) & 0xfffff == 0x1031e and
                int(echo, 0) == seq << 20 | 0x41e and int(verdict) == 0 and
                abs(hz - rates[row]) <= 10000000 and vote == (seq, row, indices[row], ib[indices[row]]),
                f"Inconsistent DCVS/BW row seq={seq}")
        require(0 <= int(before) < (590 if row > prev else 700) and 0 <= int(after) < 700 and
                (not votes or votes[-1]["us"] < at) and (event == 0 if phase != 8 else 0 < event <= at),
                "Invalid temperature, event or time order")
        votes.append(dict(seq=seq, phase=phase, row=row, index=indices[row], us=at, event=event,
                          hz=hz, fence=fence, thermal=[int(before), int(after)]))
        prev = row
    samples = rows(SAMPLE, log)
    for phase, level, at, hz, hot, fence in samples:
        require(1 <= level <= 5 and abs(hz - rates[level]) <= 10000000 and 0 <= hot < 700,
                "Invalid GCC/TSENS reading")
    return cold, votes, samples


def sustained(log, votes, samples, records):
    """Validate one uninterrupted pre-client interval and the four pacing counters."""
    require(len(votes) == 8 and all(v["fence"] == 0 and max(v["thermal"]) < 580 for v in votes),
            "Unexpected client, clock change or thermal limit during extended soak")
    require([r[0] for r in records] == [1]+[5]*36 and all(r[8] == 0 for r in records),
            "Expected baseline and 36 uninterrupted 585 MHz blocks")
    require([s[:2] for s in samples] == [(0, 1)]*2+[(2, 5)]*37 and
            all(hot < 580 and fence == 0 for _, _, _, _, hot, fence in samples) and
            all(a[2] < b[2] for a, b in zip(samples, samples[1:])) and samples[1][2] < votes[0]["us"],
            "Incomplete pre-client GCC measurements")
    rest = rows(REST, log)
    require(len(rest) == 1 and rest[0][0] == 3 and rest[0][2:4] == (24, 0) and
            votes[-1]["us"] <= rest[0][1] and rest[0][4] < 580 and
            "adreno-native: user fence=" not in log.partition("nabu-rest: phase=3 ")[0],
            "Missing clean return to 257 MHz before the first client")
    # Ignore unrelated telemetry between printk records but reject reordered,
    # duplicated or unparseable pacing and batch reports.
    markers = re.findall(r"nabu-(pace|soak|sample|rest):", log)
    require(markers == ["sample", "sample", "soak", "sample"] +
            ["sample", "pace", "soak"]*36 + ["rest"], "Unexpected extended sample order")
    pace = rows(PACE, log)
    require(len(pace) == 36, "Missing pacing evidence")
    windows = []
    prev_us, prev_ticks, peak = 0, 0, 0
    prev_bins = [0]*4
    for i, (record, report, sample) in enumerate(zip(records[1:], pace, samples[3:])):
        _, us, batches, _, ticks, hot, _, done, _ = record
        at, stage, current, *bins = report
        delta = [b-a for a,b in zip(prev_bins, bins)]
        wall = us - prev_us
        require(at == us and 0 <= stage <= 3 and sum(bins) == batches and min(delta) >= 0 and
                current == sample[4] and max(peak, current) <= hot < 580 and (done or wall >= 5000000),
                f"Invalid pacing, interval or temperature in extended block {i+1}")
        require(wall > 0, "Invalid pacing time")
        windows.append(dict(elapsed_us=us, interval_us=wall, stage=stage, stage_batches=delta,
                            hz=sample[3], hot_tenths=current, peak_tenths=hot,
                            cp_busy_pct=round(100*(ticks-prev_ticks)/19.2/wall, 3)))
        prev_bins, prev_us, prev_ticks, peak = bins, us, ticks, hot
    return dict(blocks=windows, stage_batches=prev_bins, returned_us=rest[0][1],
                returned_hz=votes[-1]["hz"])


def stress(log, votes, samples, extended=False):
    require([v["row"] for v in votes[:8]] == PATH and
            [v["phase"] for v in votes[:8]] == [1]*4 + [3]*4 and
            all(v["fence"] == 0 for v in votes[:4]), "Incomplete pre-client sweep")
    output = []
    first = 3012
    records = rows(SOAK, log)
    pacing = sustained(log, votes, samples, records) if extended else None
    for row, phase, limit in [(1, 0, 2000000), (5, 2, 180000000 if extended else 45000000)]:
        run = [r for r in records if r[0] == row]
        measured = [(at, hz) for p, r, at, hz, hot, f in samples if p == phase and r == row]
        require(run and len(measured) == len(run)+1, "Missing duration or frequency samples")
        t0 = measured[0][0]
        last_us = last_batches = last_ticks = 0
        for n, (_, us, batches, reps, ticks, hot, ptr, done, reason) in enumerate(run):
            wall = us - last_us
            pos = (first + batches * (reps+3)*4) % 8192
            # A first client may claim the ring between two batches. Its
            # 24-word submission is outside the CP timing of the benchmark.
            if reason == 2:
                require(row == 5 and done and measured[-1][0] > t0 and votes[4]["fence"] == 1 and
                        f"user fence=1 observed=1 RPTR={ptr} WPTR={ptr} fault=0" in log and
                        re.search(r"^tl: q 1 took [1-9]\d* from ", log, re.M), "Unverified client handoff")
                pos = (pos + 24) % 8192
            require(0 < wall <= 5500000 and reps == 256 and batches > last_batches and
                    0 < (ticks-last_ticks)*10 <= wall*192 and 0 <= hot < 580 and
                    ptr == pos and reason in (0, 2) and
                    done == (n == len(run)-1) and abs(measured[n+1][0] - t0 - us) < 100000,
                    f"Short, interrupted or invalid soak row={row} part={n}")
            last_us, last_batches, last_ticks = us, batches, ticks
        first = ptr
        require((limit if reason == 0 else 30000000) <= us < limit+100000, "Unexpected load duration")
        if row == 5:
            require(votes[3]["us"] <= t0 < measured[-1][0] < votes[4]["us"], "Invalid 585 MHz interval")
        output.append(dict(row=row, elapsed_us=us, batches=batches, blits=batches*reps, ticks=ticks,
                           cp_busy_pct=round(100*ticks/19.2/us, 3), peak_tenths=max(x[5] for x in run),
                           samples_hz=[hz for at,hz in measured], final_ptr=ptr, stop="first_client" if reason == 2 else "time",
                           fills_per_second=round(1e6*reps*batches/us, 1)))
    if extended:
        output[-1]["pacing"] = pacing
    return output


def ui(log, votes, samples, isolated, locked=False):
    data = fps["measure"](log, locked)
    require(data["valid"], f'Incomplete gesture trace: {data["errors"]}')
    phases = votes[:8] if isolated else votes[8:16]
    if isolated:
        base = samples
        require(base and base[0][:2] == (0, 1), "Missing initial clock")
        votes = [dict(seq=16, row=1, us=base[0][2], hz=base[0][3])] + votes
    require([v["row"] for v in phases] == PATH and
            [v["phase"] for v in phases] == [5]*4 + [6]*4, "No full UI sweep")
    h = [(at, hz) for p, r, at, hz, hot, f in samples if p == 5 and r == 5]
    require(h and phases[3]["us"] < h[-1][0] < phases[4]["us"], "Missing final high clock")
    for key in ("low_all", "high"):
        high = key == "high"
        for i in data[key]["actions"]:
            w = data["windows"][str(i)]
            start, end = w["down_us"], w["up_us"] + 500000
            before = [v for v in votes if v["us"] <= start]
            require(before and before[-1]["row"] == (5 if high else 1) and
                    not any(start < v["us"] <= end for v in votes), "Transition in measurement")
            if high:
                require(end < h[-1][0], "High clock not confirmed after workload")
            w["confirmed_seq"] = before[-1]["seq"]
    # Also compare the two directions and both control blocks separately.
    windows = {int(i): w for i, w in data["windows"].items()}
    def group(ids):
        return fps["aggregate"](windows, ids)
    data["control_before"] = group((5, 6, 7, 8))
    data["control_after"] = group((19, 20, 21, 22))
    data["direction"] = {}
    for direction in (("return",) if locked else ("left", "right")):
        data["direction"][direction] = {
            k: group([i for i in data[k]["actions"] if windows[i]["direction"] == direction])
            for k in ("low", "high")}
    data["interval_change_percent"] = round(100 * (
        data["high"]["done_interval_fps"] / data["low"]["done_interval_fps"] - 1), 2)
    data["frequency_verified"] = True
    data["change_percent"] = round(100*(data["high"]["fps"]/data["low"]["fps"]-1), 2)
    if data["low"]["active_frames"]:
        data["active_change_percent"] = round(100*(
            data["high"]["active_fps"]/data["low"]["active_fps"]-1), 2)
    data["high_clock_samples"] = h
    return data


def observed(log, votes, samples, locked=False):
    """Report partial clock coverage separately from the six-pair experiment."""
    data = fps["measure"](log, locked)
    require(data["valid"], f"Incomplete frame log: {data['errors']}")
    first_touch = next((i for i, v in enumerate(votes) if v["phase"] in (8, 9)), len(votes))
    votes = votes[:first_touch]
    if not votes:
        # The guard can reject the entire sweep. Only label these as
        # baseline windows with independent clock and scheduler evidence.
        seen = rows(re.compile(r"nabu-ui: seen=(\d+) row=(\d+) at=(\d+) hot=(\d+) fence=(\d+)"), log)
        rest = rows(REST, log)
        samples = [s for s in samples if s[0] in (0, 5)]
        rest = [r for r in rest if r[0] == 6]
        require(len(samples) == 2 and samples[0][:2] == (0, 1) and samples[1][:2] == (5, 1)
                and samples[1][4] >= 580 and len(rest) == 1 and rest[0][0] == 6 and rest[0][2] == 16
                and samples[0][2] < samples[1][2] < rest[0][1] and
                [(idx, row) for idx, row, *_ in seen] == [(i, 1) for i in range(1, 23)] and
                seen[8][3] >= 580 and seen[8][2] <= samples[1][2] < rest[0][1] < seen[9][2],
                "Cannot establish thermal refusal and continued 257 MHz operation")
        return dict(complete=False, covered_actions=[], matched_controls=[], high=None, low=None,
                    high_us=0, confirmed=None, diagnostic_overlap=[], change_percent=None,
                    full_control=data["low"], all_low=data["low_all"], skipped_at_257=data["high"],
                    scenario=data["scenario"], thermal_end_tenths=samples[1][4], reason="hot_before_ramp")
    if len(votes) < 8:
        count = len(votes) // 2
        peaks = [s for s in samples if s[0] == 5]
        require(0 < count < 4 and [v["phase"] for v in votes] == [5]*count+[6]*count and
                [v["row"] for v in votes] == list(range(2, 2+count))+list(range(count, 0, -1)) and
                len(peaks) == 1 and peaks[0][1] == count+1 and peaks[0][4] >= 580 and
                votes[count-1]["us"] < peaks[0][2] < votes[count]["us"] and
                votes[0]["us"] > data["windows"]["8"]["up_us"]+500000 and
                votes[-1]["us"] < data["windows"]["19"]["down_us"], "Incomplete UI ramp")
        return dict(complete=False, covered_actions=[], matched_controls=[], high=None, low=None,
                    high_us=0, confirmed=None, diagnostic_overlap=[], change_percent=None,
                    full_control=data["low"], all_low=data["low_all"], scenario=data["scenario"],
                    thermal_end_tenths=peaks[0][4], reason="hot_during_ramp")
    require([v["row"] for v in votes] == PATH and
            [v["phase"] for v in votes] == [5]*4 + [6]*4, "Missing UI ramp")
    upper = [at for phase, level, at, *_ in samples if phase == 5 and level == 5]
    require(votes[0]["us"] > data["windows"]["8"]["up_us"]+500000 and
            votes[-1]["us"] < data["windows"]["19"]["down_us"], "Unconfirmed baseline")
    start = votes[3]["us"]
    require(upper and start < upper[-1] < votes[4]["us"], "No verified high-clock interval")
    end = upper[-1]
    controls = fps["LOW"]
    by_index = {int(i): w for i, w in data["windows"].items()}
    selected, matched = [], []
    for i, j in zip(fps["HIGH"], controls):
        w, c = by_index[i], by_index[j]
        require(w["direction"] == c["direction"], "Direction mismatch")
        if w["down_us"] >= start and w["up_us"] + 500000 <= end:
            require(c["up_us"] + 500000 < votes[0]["us"] - 100000 or
                    c["down_us"] > votes[7]["us"], "Invalid control")
            selected.append(i)
            matched.append(j)
    dropped = fps["dropped_ids"](log)
    frames = [f for f in fps["numbers"](fps["FRAME"], log) if f[9] and f[0] not in dropped]
    overlap = []
    for i, w in by_index.items():
        down = w["down_us"]
        lo, hi = max(start, down), min(end, w["up_us"] + 500000)
        if hi <= lo:
            continue
        def written(t):
            return [f[0] for f in frames if t + lo - down <= f[3] < t + hi - down]
        ids = written(down)
        # On the lock screen the frequency markers use a much smaller
        # motion. Compare them only to the same motion entirely at 257 MHz.
        candidates = (17,) if locked and i in (9,17) else fps["ALL_LOW"]
        same = {}
        for k in candidates:
            ref = by_index[k]
            t = ref["down_us"]
            if (ref["direction"] == w["direction"] and hi-down <= ref["window_us"] and
                    (t + hi-down < votes[0]["us"] - 100000 or t > votes[7]["us"])):
                same[k] = written(t)
        overlap.append(dict(action=i, offset_us=lo-down, duration_us=hi-lo, frame_ids=ids, control_ids=same))
    # Keep any full warm-up window separate. Its timing is useful for
    # diagnosis but it must never rescue a failed six-pair experiment.
    exploratory = None
    if locked:
        extra = [i for i in (10, *fps["HIGH"])
                 if by_index[i]["down_us"] >= start and by_index[i]["up_us"] + 500000 <= end]
        if extra and len(selected) < len(fps["HIGH"]):
            trial = fps["aggregate"](by_index, extra)
            base = data["low"]
            exploratory = dict(high=trial, low=base,
                               before=fps["aggregate"](by_index, fps["LOW"][:3]),
                               after=fps["aggregate"](by_index, fps["LOW"][3:]),
                               windows=[by_index[i] for i in extra],
                               observed_difference_percent=round(100*(trial["fps"]/base["fps"]-1), 2),
                               active_difference_percent=round(100*(trial["active_fps"]/base["active_fps"]-1), 2)
                               if base["active_frames"] else None)
    return dict(complete=len(selected) == 6, covered_actions=selected, matched_controls=matched,
                exploratory=exploratory,
                high=fps["aggregate"](by_index, selected), low=fps["aggregate"](by_index, matched),
                high_us=end-start, confirmed=[start, end], diagnostic_overlap=overlap,
                scenario=data["scenario"], change_percent=None,
                full_control=data["low"], all_low=data["low_all"], thermal_end_tenths=next(s[4] for s in samples if s[2] == end))


def gesture_evidence(log, votes, ft, physical_only):
    if physical_only:
        require(not ft["rwtouch"] and not fps["MARK"].search(log) and
                "nabu-ui: physical-only seq=16 row=1" in log, "Expected physical-only mode")
        live = votes
    else:
        live = [v for v in votes if v["phase"] in (8, 9)]
        require(not live or votes[-len(live):] == live, "Intermixed physical and programmed votes")
        if live:
            trigger = [at for i, at in rows(fps["MARK"], log) if i == 22]
            require(len(trigger) == 1 and trigger[0] < live[0]["event"], "Premature physical boost")
    cycles, current = [], []
    for v in live:
        current.append(v)
        if v["row"] == 1:
            cycles.append(one_gesture(log, current, ft))
            current = []
    require(len(cycles) <= (3 if physical_only else 1), "Too many physical cycles")
    prefix = prefix_clock(log, live, ft) if physical_only else None
    full = any(c["verified"] and c["active_585"] for c in cycles)
    return dict(verified=any(c["verified"] for c in cycles), cycles=cycles,
                verified_585=full or bool(prefix), full_fifo_585=full, fifo_prefix_clock=prefix,
                physical_markers=rows(fps["PHYSICAL"], log), open_cycle=current,
                fifo_accepted_tracks=len(ft["fifo_accepted_tracks"]))


def prefix_clock(log, live, ft):
    """A raw MOVE after the measured 585 MHz vote can prove overlap even
    when the FIFO logger hits its cap before UP. Preserve that distinction.
    Never accept a synthetic/mixed run, an inferred point or a missing UP.
    """
    limit = ft.get("fifo", {}).get("ui_limit")
    if (limit not in (96, 512) or ft["fifo"]["ui"] != limit or ft["errors"] or not ft["ready"] or
            not ft["boost"] or ft["rwtouch"] or fps["MARK"].search(log) or
            not re.search(rf"^cmdline: .*\bftm5_trace={limit}\b", log, re.M)):
        return None
    unfinished = []
    touch["fifo_sequences"](log.split("\n"), 0, unfinished=unfinished)
    if len(unfinished) != 1:
        return None
    points = unfinished[0]
    if (len(points) < 3 or points[0]["type"] != 1 or points[-1]["fifo"] != limit or
            any(p["type"] != 2 for p in points[1:]) or
            any(p["fifo"] != points[0]["fifo"]+i or "input_us" not in p for i,p in enumerate(points))):
        return None
    stamps = [p["posted_us"] for p in points]
    if stamps != sorted(set(stamps)) or not points[0].get("accepted"):
        return None
    first = stamps[0]
    marks = rows(fps["PHYSICAL"], log)
    bounds = [(a, b) for (k,a),(m,b) in zip(marks,marks[1:])
              if k == 1 and m == 3 and 0 <= first-a <= 3000 and b > stamps[-1]]
    if len(bounds) != 1:
        return None
    down, up = bounds[0]
    posts = sorted((p for p in rows(touch["POST"], log) if down <= p[-1] <= up+3000),
                   key=lambda p:p[-1])
    if (not posts or [p[-1] for p in posts[:len(points)]] != stamps or
            [p[0] for p in posts] != [1] + [2]*(len(posts)-2) + [3] or
            any(p[1] != points[0]["id"] for p in posts) or
            posts[-1][2:4] != posts[-2][2:4] or posts[-1][-1] < up):
        return None
    sent = rows(touch["SENT"], log)
    if not any(k == 3 and t == posts[-1][-1] and t <= r <= s and ok for k,t,r,s,ok in sent):
        return None
    for i, v in enumerate(live):
        at = v["us"]
        if v["row"] != 5 or not first < at < stamps[-1] or i < 3:
            continue
        cycle = live[i-3:i+5]
        if ([step["row"] for step in cycle] != PATH or
                [step["phase"] for step in cycle] != [8]*4+[9]*4 or
                not all(down <= step["event"] <= step["us"] <= at for step in cycle[:4]) or
                cycle[0]["event"] not in (down, *stamps[1:]) or cycle[4]["us"] <= up or
                not any(p.get("accepted") and p["posted_us"] < at for p in points[1:]) or
                not any(p.get("accepted") and p["posted_us"] > at for p in points[1:])):
            continue
        return dict(fifo_range=[points[0]["fifo"], limit], fifo_up=False, accepted_up=True,
                    physical_down_us=down, physical_up_us=up, posts=len(posts), measured_us=at,
                    measured_hz=v["hz"], latency_us=at-down, remaining_contact_us=up-at,
                    last_raw_move_us=stamps[-1], returned_us=cycle[-1]["us"],
                    returned_hz=cycle[-1]["hz"], seq=v["seq"])
    return None


def one_gesture(log, live, ft):
    markers = rows(fps["PHYSICAL"], log)
    result = dict(verified=False, markers=markers, max_hz=0, returned=False,
                  accepted_fifo=len(ft["fifo_accepted_tracks"]))
    if not markers or not live:
        return result
    high = [v for v in live if v["phase"] == 8]
    down = [v for v in live if v["phase"] == 9]
    require(high and len(high) <= 4 and live == high+down and [x["row"] for x in live] ==
            list(range(2, 2+len(high))) + list(range(len(high), 0, -1)) and len(high) == len(down),
            "Partial physical boost")
    result.update(max_hz=high[-1]["hz"], returned=live[-1]["row"] == 1)
    for track in ft["fifo_accepted_tracks"]:
        start, end = track["down"]["posted_us"], track["up"]["posted_us"]
        inside = [v for v in high if start <= v["us"] <= end and
                  start - 3000 <= v["event"] <= v["us"] <= v["event"] + 350000]
        # A tap can finish between two polls. Record this separately:
        # a boost in the freshness tail is not a measured in-gesture clock.
        aligned = (ft["ready"] and ft["boost"] and not ft["errors"] and
                any(t == 1 and 0 <= start - at <= 3000 for t, at in markers) and
                any(t == 3 and 0 <= end - at <= 3000 for t, at in markers))
        if (aligned and end < high[0]["us"] <= end + 350000
                and all(0 <= end-v["event"] <= 3000 for v in high)):
            result.update(post_release=True, start_us=start, end_us=end, active_hz=[],
                          returned_us=live[-1]["us"])
        if aligned and inside and high[0] in inside:
            result.update(verified=True, start_us=start, end_us=end, active_hz=[v["hz"] for v in inside],
                          active_585=any(v["row"] == 5 for v in inside),
                          returned_us=live[-1]["us"])
            break
    return result


def joined(run, captures):
    """Retain the immutable boot header once, then append only proven overlapping log tails."""
    merged = b""
    meta = []
    for name in captures:
        require(re.fullmatch(r"[a-zA-Z0-9_-]+", name), "Invalid capture name")
        src = run / name
        rec = json.loads((src / "capture.json").read_bytes())
        require(rec.get("finished_utc") and rec["serial"] == "xnuloader" and rec["errors"] == {},
                "Capture incomplete")
        raw, log = [proofs["checked"](src / f, rec["artifacts"][f]) for f in ("kernel.raw", "kernel.log")]
        require(log == raw.replace(b"\0", b"").decode(errors="replace").encode(), "Decode mismatch")
        start = 0
        if merged:
            require(log[:65536] == merged[:65536], "Mixed boots")
            witness = merged[-8192:]
            offset = log.find(witness)
            require(offset >= 0 and log.count(witness) == 1, "Missing or ambiguous 8 KiB overlap: " + name)
            start = offset + len(witness)
        merged += log[start:]
        meta.append(dict(capture=name, sha256=sha256(log).hexdigest(), appended=len(log)-start))
    return merged, meta



def check_input_source(replay, manifest, words, log):
    """Keep simulated activity out of every physical-input result."""
    setting = [w for w in words if w.partition("=")[0] == "a640_replay"]
    if not replay:
        require(not setting and "input_replay" not in manifest and "nabu-replay:" not in log,
                "Unexpected input replay in a normal benchmark")
        return
    meta = manifest.get("input_replay")
    require((meta is True or (isinstance(meta, dict) and meta)) and
            setting == ["a640_replay=1"] and
            {"a640_physical=1", "a640_bench=1", "ftm5_trace=512"}.issubset(words) and
            re.search(r"^nabu-replay: \S", log, re.M), "Missing isolated input replay evidence")
    # A directory listing of the rwtouch binary is normal, executing it isn't.
    require(not any(marker in log for marker in ("tl: p ", "nabu-gate:", "nabu-ui: physical="))
            and not fps["MARK"].search(log) and
            not any(touch["RWT"].match(line.strip()) for line in log.split("\n")),
            "Mixed input during isolated replay")


def benchmark(run, kit, capture, need_ui=False, need_touch=False, parts=(), report_coverage=False,
              replay=False):
    require(not replay or not (need_ui or need_touch or report_coverage), "Mixed replay request")
    dt = bw["table"]["verify_dtb"]()
    manifest = json.loads((kit / "manifest.json").read_bytes())
    require(manifest["files"]["cepheus-ufs-loader.img"]["sha256"] == dcvs["helpers"]["LOADER_HASH"]
            and manifest.get("storage_write") is None and manifest.get("continuous_session") is False
            and manifest["return_after_seconds"] == 265 and manifest["lease_seconds"] == 300, "RX2 policy changed")
    proof = proofs["summarize"](run, kit, capture, timed_read_only=True)
    require(proof["evidence_verified"] and proof["ufs"]["root_mount_verified"] and
            not proof["ufs"]["write_window"] and not proof["ufs"]["watcher_registered"], "UFS verification")
    words = proof["kernel_cmdline"].split()
    keys = [w.partition("=")[0] for w in words]
    trace = touch["trace_limit"](words)
    require(trace is not None, "Unsupported FTM5 trace profile")
    touch_args = {w for w in dcvs["helpers"]["TOUCH"] if not w.startswith("ftm5_trace=")}
    wanted = {"a640_bw=1", "a640_dcvs=2", "a640_queue=1", "ufs_write=0", "gpu=0", "metal=1",
              "adreno_native=7", "touchscreen=1", "cpufreq=0", "ddr=0", "haptic=0", "autounlock=0",
              "buttons=0", "thermal=1", "gpu_lease_secs=300", "loader_return_after=265",
              "a640_bench=1", "a640_touch_boost=1", f"ftm5_trace={trace}", *touch_args}
    require(len(keys) == len(set(keys)) and wanted.issubset(words) and
            not {"a640_gx", "a640_sweep", "a640_nabu", "gpu_lease_renew",
                 "osm_ui", "th_period_ms"}.intersection(keys), "Unexpected command line")
    isolated = "a640_ui_only=1" in words
    physical_only = "a640_physical=1" in words
    extended = "a640_soak" in keys
    if extended:
        require("a640_soak=180" in words and not {"a640_ui_only", "a640_physical"}.intersection(keys)
                and not (need_ui or need_touch or report_coverage), "Expected isolated 180-second soak")
    require(not (isolated and physical_only) and not (physical_only and need_ui), "Mixed benchmarks")
    raw, meta = joined(run, [*parts, capture])
    log = raw.decode()
    check_input_source(replay, manifest, words, log)
    diagnostic = proof["diagnostic"]
    if parts:
        diagnostic = proofs["diagnostic"]("native-ca", log)
        require(not diagnostic["faulted_submissions"], "Fault in earlier snapshot")
    require("ufs-and-owner-verified=1" in log and "gpu-verified=1" in log and
            "nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4" in log and
            "runtime adopted touchscreen=1 RPMh handoff serialized" in log, "Missing PERF/RX2/FTM5 handoff")
    fence = proof["fence"] or {}
    require(fence.get("expected") and fence["observed"] == fence["expected"] and
            proof["readback"] == "0x600dc0de" and not diagnostic["faulted_submissions"], "CP evidence failed")
    locked = manifest.get("ram_root", {}).get("change") in (
        "RAM only, 22 lock screen pulls", "RAM only, 22 lock screen pulls (delayed)")
    require(not locked or isolated, "Lock screen requires isolated mode")
    cold, votes, samples = clocks(log, physical_only or (isolated and (report_coverage or need_touch)))
    if isolated:
        require("nabu-ui: isolated seq=16 row=1" in log and "nabu-soak: row=" not in log,
                "Unexpected preconditioning")
    load = [] if isolated or physical_only else stress(log, votes, samples, extended)
    temps = list(map(int, re.findall(r"^tl: h at \d+ hottest (\d+) sensor ", log, re.M)))
    require(temps and max(temps) < 700, "Missing thermal stream or overheat")
    ft = touch["summarize"](log)
    if physical_only:
        require(ft["cmdlines_seen"] == 1 and ft["fifo"]["ui_limit"] == trace and not ft["errors"],
                "Incomplete or inconsistent FTM5 physical trace")
    out = dict(capture=capture, kernel_sha256=manifest["files"]["kernel.macho"]["sha256"],
               captures=meta, merged_sha256=sha256(raw).hexdigest(), dtb_sha256=dt["dtb_sha256"],
               cold=cold, votes=votes, samples=samples, load=load, sample_count=len(temps),
               peak_tenths=max([*temps, *(s[4] for s in samples),
                                *(t for v in votes for t in v["thermal"]), *(r["peak_tenths"] for r in load)]),
               fence=fence, readback=proof["readback"], verdict=diagnostic["verdict"],
               linked_swaps=len(diagnostic["gpu_linked_swaps"]), metal_refusals=len(diagnostic["refused"]),
               submissions_in_last_capture=len(proof["client_submissions"]), faults=len(diagnostic["faulted_submissions"]),
               ufs_write=False, ftm5_ready=ft["ready"], ftm5_errors=ft["errors"])
    if report_coverage:
        require(isolated and diagnostic["verdict"] == "ca_compositor_verified", "Expected isolated UI test")
        out["coverage"] = observed(log, votes, samples, locked)
    if report_coverage or need_ui or need_touch or physical_only:
        require(diagnostic["verdict"] == "ca_compositor_verified" and
                diagnostic["gpu_linked_swaps"], "Missing GPU-backed composition")
        if replay:
            require(ft["ready"] and ft["boost"] and not ft["rwtouch"] and not ft["contacts"]
                    and not ft["fifo"]["pointer_packets"], "Unexpected FTM5 state or input during replay")
            return dict(out, touch=None, replay=True)
        if need_ui:
            out["ui"] = ui(log, votes, samples, isolated, locked)
        out["touch"] = gesture_evidence(log, votes, ft, physical_only)
        require(not need_touch or (out["touch"]["verified"] and not out["touch"]["open_cycle"]),
                "Missing physical input, boost or return")
    return out


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", type=Path, default=dcvs["helpers"]["INPUT"] / "a640-bench-ro-kit")
    cli.add_argument("--capture", default="live")
    cli.add_argument("--prefix", nargs="+", default=[], help="Earlier captures in order for rolling logs")
    cli.add_argument("--coverage", action="store_true", help="show actual time coverage including thermal exits")
    cli.add_argument("--ui", action="store_true")
    cli.add_argument("--touch", action="store_true")
    args = cli.parse_args()
    require(re.fullmatch(r"[a-zA-Z0-9_-]+", args.capture), "Single capture required")
    print(json.dumps(benchmark(args.run.resolve(), args.kit.resolve(), args.capture, args.ui, args.touch, args.prefix, args.coverage), indent=2))

