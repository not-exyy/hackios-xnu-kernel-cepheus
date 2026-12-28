#!/usr/bin/env python3
"""Verify a saved owner session of the long interactive kit: real gestures, lock/wake and frames."""
import argparse
import bisect
import json
import math
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
long = runpy.run_path(str(HERE / "check-long.py"))
api, require, src = long["api"], long["require"], long["src"]
proofs = api["proofs"]
BASE, RATE, LEASE, TEMP = long["BASE"], long["RATE"], long["LEASE"], long["TEMP"]
FRAME = long["FRAME"]
RENEWAL, BUSY = long["RENEWAL"], long["BUSY"]
FB_PAUSED, FB_RESUMED = long["FB_PAUSED"], long["FB_RESUMED"]
SAMPLE = re.compile(r"^fb-te: sample=(\d+) edge_us=(\d+) period_us=(\d+)$")
VOTE_LINE = re.compile(r"^nabu-interactive: seq=(\d+) row=(\d+) at=(\d+) event=(\d+) fence=(\d+)$")
GATE = re.compile(r"^nabu-gate: finger=(\d+) up=(\d+) first=(\d+)$", re.M)
# The loader can append a complete input record to another thread's partial line.
TOUCH = re.compile(r"tl: p (\d+) (\d+) (\d+) (\d+) at (\d+)$", re.M)

# The poll runs every ~42 ms (25 ms sleep plus the vote). One contended lock skips a
# whole poll. At the top the filter falls on release (an UP in the tick before the fall),
# on the screen going off, or when no qualifying motion has arrived for 250 ms; the
# release latency after UP and the stale latency after the last touch are bounded.
STEP_MIN, STEP_MAX, RELEASE_MAX = 35000, 120000, 400000
STALE_MIN = 250000


def votes_of(log):
    steps = api["dcvs"]["VOTE"].findall(log)
    marks = api["rows"](RATE, log)
    bus = api["rows"](api["VOTE"], log)
    baseline = BASE.findall(log)
    require(len(baseline) == 1 and abs(int(baseline[0]) - api["rates"][1]) <= 10000000,
            "Missing measured 257 MHz baseline")
    require(len(steps) == len(marks) == len(bus) == log.count("nabu-dcvs:") ==
            log.count("nabu-interactive:") - 1 == log.count("nabu-bw: vote") and marks,
            "Unexpected or incomplete GPU transitions")
    order = re.findall(r"^nabu-(interactive: baseline|dcvs: load|bw: vote|interactive: seq=)", log, re.M)
    require(order == ["interactive: baseline"] + ["dcvs: load", "bw: vote", "interactive: seq="] * len(marks),
            "Reordered HFI, BW or interactive records")
    votes = []
    for number, (mark, step, vote) in enumerate(zip(marks, steps, bus), 7):
        mode, seq, level, ack, echo, verdict, hz, before, after = step
        serial, point, at, event, fence = mark
        row = point
        before, after, hz = map(int, (before, after, hz))
        require(1 <= row <= 5 and number <= 0xfff, "Invalid GPU level or HFI sequence")
        index = api["indices"][row]
        require(mode == "load" and serial == int(seq) == number and row == point == int(level)
                and int(ack, 0) & 0xfffff == 0x1031e and int(echo, 0) == (number << 20 | 0x41e)
                and int(verdict) == 0 and vote == (number, row, index, api["ib"][index])
                and abs(hz - api["rates"][row]) < 1000000 and 0 <= before < 700 and 0 <= after < 700
                and (not votes or (votes[-1]["us"] < at and votes[-1]["fence"] <= fence)),
                f"Inconsistent HFI, BW, GCC or thermal evidence at seq={number}")
        votes.append(dict(seq=number, row=row, us=at, event=event, fence=fence, hz=hz,
                          index=index, thermal=[before, after]))
    return int(baseline[0]), votes


def touches_of(log):
    """Reconstruct the physical filter per slot and tie each eligible MOVE to its own UP."""
    posts = api["rows"](TOUCH, log)
    require(len(posts) == log.count("tl: p ") and
            all(a[-1] <= b[-1] for a, b in zip(posts, posts[1:])), "Invalid physical touch stream")
    slots = {}
    for post in posts:
        if post[0] in (1, 2, 3):
            slots.setdefault(post[1], []).append(post)
    gates, by_hint = [], {}
    for finger, events in slots.items():
        hints, samples = src["model"]["expected"](events)
        ends = iter(samples)
        for (kind, _, _, _, at), hint in zip(events, hints):
            if kind == 1:
                duration, first = next(ends)
                contact = dict(up=at + duration, moves=[])
                gates.append((finger, contact["up"], at + first if first is not None else 0))
            if hint == at:
                require(at not in by_hint, "Ambiguous simultaneous physical motion")
                by_hint[at] = contact
                contact["moves"].append(at)
    require(gates and len(gates) == log.count("nabu-gate:") and
            api["rows"](GATE, log) == sorted(gates, key=lambda g: g[1]),
            "Missing or inconsistent physical gate")
    return by_hint


def bursts_of(votes, touches, dark):
    """Split the recorded transitions into 257 -> ... -> 257 bursts."""
    require(votes and votes[0]["row"] == 2, "First transition is not a rise from 257 MHz")
    out, cur = [], None
    for i, v in enumerate(votes):
        prev = votes[i - 1] if i else None
        if prev is None or prev["row"] == 1:
            require(v["row"] == 2 and v["event"], "A burst must start from the floor on a fresh signal")
            require(v["seq"] - 1 <= 0xfff - 8, "Insufficient HFI budget to start a burst")
            cur = dict(first_seq=v["seq"], last_seq=v["seq"], rows=[], seqs=[], rise=[], fall=[],
                       top=1, event=v["event"], open=True)
            out.append(cur)
        else:
            require(abs(v["row"] - prev["row"]) == 1, "Non-adjacent GPU level step")
        if v["row"] > (prev["row"] if prev else 1):
            require(not cur["fall"], "Rise during a latched descent")
            require(v["event"] in touches and v["event"] <= v["us"] and v["us"] - v["event"] < 250000
                    and (not prev or touches[v["event"]]["up"] > prev["us"])
                    and (not cur["rise"] or v["event"] >= cur["rise"][-1]["event"]),
                    "Rise without a fresh motion signal")
            require(v["thermal"][0] < 580, "Rise above the thermal limit")
            if prev is None or prev["row"] == 1:
                require(v["thermal"][0] < 560, "Rise started at the hot threshold")
            cur["rise"].append(v)
        else:
            require(v["event"] == 0, "Descent carried a motion signal")
            cur["fall"].append(v)
        cur["rows"].append(v["row"])
        cur["seqs"].append(v["seq"])
        cur["last_seq"] = v["seq"]
        cur["top"] = max(cur["top"], v["row"])
        if v["row"] == 1:
            cur["open"] = False
            cur = None
    bursts = []
    for b in out:
        rise, fall = b["rise"], b["fall"]
        contact = touches[rise[-1]["event"]]
        up = contact["up"]
        rise_gaps = [y["us"] - x["us"] for x, y in zip(rise, rise[1:])]
        fall_gaps = [y["us"] - x["us"] for x, y in zip(fall, fall[1:])]
        require(all(STEP_MIN <= g <= STEP_MAX for g in rise_gaps + fall_gaps),
                "Irregular transition cadence")
        release_gap = trigger = up_gap = touch_gap = None
        if fall:
            release_gap = fall[0]["us"] - rise[-1]["us"]
            require(release_gap >= STEP_MIN, "Descent before the top vote settled")
            f0 = fall[0]["us"]
            moves = contact["moves"]
            last_move = moves[bisect.bisect_right(moves, f0) - 1]
            touch_gap = f0 - (up if up <= f0 else last_move)
            # The worker samples the hint before the HFI vote and logs its completion.
            # UP can therefore precede even a single rise's completion.
            released = up <= f0 and f0 - up <= STEP_MAX
            stale = up > f0 and STALE_MIN <= touch_gap <= RELEASE_MAX and f0 - rise[0]["us"] < 2000000
            dark_off = any(d["seqs"] and d["seqs"][0] in (fall[0]["seq"], fall[0]["seq"] + 1)
                           and set(d["seqs"]) <= {v["seq"] for v in fall} for d in dark)
            trigger = "release" if released else "dark" if dark_off else "stale" if stale else None
            require(trigger is not None, "Descent without release, still finger or display off")
            up_gap = f0 - up if released else None
        bursts.append(dict(first_seq=b["first_seq"], last_seq=b["last_seq"], seqs=b["seqs"], rows=b["rows"],
                           top=b["top"], full=b["top"] == 5 and not b["open"], open=b["open"], event_us=b["event"],
                           top_before_up=b["top"] == 5 and rise[-1]["us"] < up,
                           start_us=rise[0]["us"], end_us=fall[-1]["us"] if not b["open"] else None,
                           to_top_us=rise[-1]["us"] - b["event"] if b["top"] == 5 else None,
                           release_gap_us=release_gap, trigger=trigger, up_gap_us=up_gap,
                           touch_gap_us=touch_gap, votes=len(b["rows"]),
                           max_late_us=max(v["us"] - v["event"] for v in rise)))
    return bursts


def align(votes, renewals, busy):
    """Renewals that landed inside a recorded transition sequence."""
    aligned = []
    for r in renewals:
        before = [v for v in votes if v["us"] < r["at"]]
        after = [v for v in votes if v["us"] > r["done"]]
        if not before or not after:
            continue
        b, a = before[-1], after[0]
        if b["row"] > 1 and a["seq"] == b["seq"] + 1 and a["us"] - b["us"] <= 250000:
            require(abs(a["row"] - b["row"]) == 1, "Renewal broke a transition sequence")
            aligned.append(dict(renewal_at=r["at"], renewal_done=r["done"], span=r["span"],
                                before_seq=b["seq"], before_row=b["row"], after_seq=a["seq"],
                                after_row=a["row"], wait_us=r["at"] - b["us"], next_us=a["us"] - r["done"],
                                busy=[t for t in busy if r["at"] - 5000 <= t <= r["done"] + 5000]))
    return aligned


def dark_of(log, votes):
    """Display-off intervals bracketed by the panel timing worker, with votes seen inside."""
    by_seq = {v["seq"]: v for v in votes}
    periods, cur, last_sample = [], None, None
    for line in log.splitlines():
        m = SAMPLE.fullmatch(line)
        if m:
            last_sample = int(m[2])
            if cur is None and periods and periods[-1]["sample_after_us"] is None:
                periods[-1]["sample_after_us"] = last_sample
                if periods[-1]["sample_before_us"] is not None:
                    periods[-1]["window_us"] = last_sample - periods[-1]["sample_before_us"]
            continue
        if line == FB_PAUSED:
            require(cur is None, "Duplicate panel pause")
            cur = dict(sample_before_us=last_sample, sample_after_us=None, seqs=[], window_us=None)
            continue
        if line == FB_RESUMED:
            require(cur is not None, "Panel resumed without a pause")
            periods.append(cur)
            cur = None
            continue
        m = VOTE_LINE.fullmatch(line)
        if m and cur is not None:
            seq, row, at, event, fence = map(int, m.groups())
            prev = by_seq[seq - 1] if seq - 1 in by_seq else None
            require(prev is not None and row < prev["row"] and event == 0,
                    "A rise was voted with the display dark")
            cur["seqs"].append(seq)
    require(cur is None, "Display left dark at the end of the session")
    return periods


def frames_of(log, votes):
    rows = [(v["us"], v["row"]) for v in votes]
    out, at = [], 0
    for match in FRAME.finditer(log):
        number, ready, shown, done, composed, target, late, lead, te, write = map(int, match.groups())
        require(ready <= shown <= composed <= done, "Invalid frame record")
        while at < len(rows) and rows[at][0] <= shown:
            at += 1
        row = rows[at - 1][1] if at else 1
        out.append(dict(id=number, ready=ready, shown=shown, done=done, late=late, row=row,
                        shown_ready=shown - ready, done_ready=done - ready))

    def stats(part):
        if not part:
            return None
        sr = sorted(f["shown_ready"] for f in part)
        dr = sorted(f["done_ready"] for f in part)
        pick = lambda xs: xs[math.ceil(.95 * len(xs)) - 1]
        return dict(frames=len(part), late=sum(f["late"] for f in part),
                    shown_ready_median_us=sr[len(sr) // 2], shown_ready_p95_us=pick(sr), shown_ready_max_us=sr[-1],
                    done_ready_median_us=dr[len(dr) // 2], done_ready_p95_us=pick(dr), done_ready_max_us=dr[-1])

    by_row = {str(row): stats([f for f in out if f["row"] == row]) for row in sorted({f["row"] for f in out})}
    return dict(total=len(out), by_gpu_row=by_row, idle=stats([f for f in out if f["row"] == 1]),
                boosted=stats([f for f in out if f["row"] > 1]))


def thermal_of(temps, votes, bursts):
    peak = max(h for _, h, _ in temps)
    at_votes = {}
    for v in votes:
        at_votes.setdefault(v["row"], []).append(v["thermal"][0])
    windows = [(b["start_us"], b["end_us"]) for b in bursts if b["end_us"] is not None]
    during = [h for t, h, _ in temps if any(a <= t <= b for a, b in windows)]
    idle = [h for t, h, _ in temps if not any(a <= t <= b for a, b in windows)]
    summary = lambda xs: dict(samples=len(xs), min=min(xs), max=max(xs)) if xs else None
    return dict(peak_tenths=peak, samples=len(temps), at_votes={str(k): [min(v), max(v)] for k, v in sorted(at_votes.items())},
                during_bursts=summary(during), idle=summary(idle),
                transition_tenths=[min(h for v in votes for h in v["thermal"]),
                                   max(h for v in votes for h in v["thermal"])])


def full_capture(run, captures):
    """Newest capture that holds the screen and the complete proof; log-only tails may follow it."""
    for name in reversed(captures):
        if (run / name / "screen.raw").is_file():
            return name
    raise ValueError("No full capture with screen.raw among captures")


def physical_input(log, ft):
    """Require controller input linked to reads as well as a matching physical filter trace."""
    require(ft["cmdlines_seen"] == 1 and ft["ready"] and ft["boost"] and not ft["errors"]
            and not ft["rwtouch"] and not ft["fifo"]["pointer_packets"] and ft["input_reads"] > 0
            and ft["physical_contact"] and ft["input_linked"] and ft["matched_posts"] > 0
            and not any(k in log for k in ("nabu-ui:", "nabu-rate:", "nabu-soak:"))
            and not any(api["touch"]["RWT"].match(s.strip()) for s in log.splitlines()),
            "Missing physical input or FTM5 fault")
    return touches_of(log)


def check(run, kit, captures):
    require(captures and all(re.fullmatch(r"[a-zA-Z0-9_-]+", c) for c in captures), "Invalid captures")
    manifest = json.loads((kit / "manifest.json").read_bytes())
    proof = proofs["summarize"](run, kit, full_capture(run, captures))
    kernel = proofs["checked"](kit / "kernel.macho", manifest["files"]["kernel.macho"])
    require(b"nabu-interactive: baseline" in kernel and b"nabu-lease: renew at=%llu done=%llu" in kernel
            and b"nabu-interactive-busy: at=%llu" in kernel and b"nabu-replay:" not in kernel
            and b"a640_replay" not in kernel, "Kernel differs from expected long interactive build")
    raw, meta = api["joined"](run, captures)
    log = raw.decode()
    words = proof["kernel_cmdline"].split()
    keys = [w.partition("=")[0] for w in words]
    wanted = ("gpu=0 metal=1 adreno_native=7 a640_queue=1 a640_interactive=1 a640_touch_boost=1 "
              "ufs=2 ufs_native=0 ufs_write=0 root_apfs=ufs_darwin loader_return_after=0 "
              "gpu_lease_secs=300 gpu_lease_renew=1 thermal=2 osm_ui=1 touchscreen=1 touch_lat=1 "
              "ftm5_probe=2 ftm5_boost=1 ftm5_pre_power=1 cpufreq=0 ddr=0 buttons=1 haptic=0").split()
    forbidden = "a640_dcvs a640_bench a640_bw a640_sweep a640_physical a640_soak a640_ui_only a640_nabu a640_gx th_period_ms".split()
    require(len(set(keys)) == len(keys) and set(wanted) <= set(words) and not set(forbidden).intersection(keys)
            and "a640_replay" not in keys and "input_replay" not in manifest
            and manifest.get("automatic_ui_input") is False
            and manifest.get("interactive_gpu") is True and manifest.get("continuous_session") is True
            and manifest.get("reference_manifest_sha256") == api["dcvs"]["helpers"]["kit"]["REFERENCE"]
            and manifest["openduet"]["sha256"]["boot_image"] == manifest["files"]["cepheus-ufs-loader.img"]["sha256"]
            and manifest["stage"] == "native-ca" and manifest["openduet"]["storage"] == "read-only"
            and manifest["openduet"]["ram_load_only"] is True and proof["evidence_verified"]
            and proof["ufs"]["root_mount_verified"] and proof["ufs"]["write_window"] is None
            and not proof["ufs"]["watcher_registered"] and "var_store: watching:" not in log
            and "backlight: request power=" not in log, "Expected read-only long owner profile")
    api["check_input_source"](False, manifest, words, log)
    ft = api["touch"]["summarize"](log)
    touches = physical_input(log, ft)
    diag = proofs["diagnostic"]("native-ca", log)
    fence = proof["fence"] or {}
    require(fence.get("expected") and fence["expected"] == fence["observed"] and proof["readback"] == "0x600dc0de"
            and diag["verdict"] == "ca_compositor_verified" and diag["gpu_linked_swaps"]
            and not diag["faulted_submissions"] and "ufs-and-owner-verified=1" in log and "gpu-verified=1" in log
            and "runtime adopted touchscreen=1 RPMh handoff serialized" in log
            and "nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4" in log
            and not any(s in log for s in ("panic(cpu", "thermal: GX diagnostic stop", "lease failed",
                                            "failed to start lease", "nabu-bw: load failed",
                                            "renewable lease failed", "nabu-interactive: failed",
                                            "nabu-interactive: suppressed", "nabu-replay: late",
                                            "nabu-replay: thread failed", "nabu-interactive: HFI budget",
                                            "nabu-dcvs: probe failed", "nabu-dcvs: worker unavailable")),
            "GPU, compositor or renewal fault")
    renewals = long["renewals_of"](log)
    busy = long["blocked"](log, renewals)
    table = api["bw"]["verify_table"](log)
    temps = api["rows"](TEMP, log)
    require(temps and all(0 <= hot < 700 for _, hot, _ in temps) and
            all(a[0] < b[0] for a, b in zip(temps, temps[1:])), "Invalid thermal stream")
    baseline, votes = votes_of(log)
    dark = dark_of(log, votes)
    require(dark, "No display-off and wake step recorded")
    bursts = bursts_of(votes, touches, dark)
    require(any(b["full"] for b in bursts), "No full 257-585-257 gesture recorded")
    aligned = align(votes, renewals, busy)
    frame_report = frames_of(log, votes)
    thermal = thermal_of(temps, votes, bursts)
    require(frame_report["total"] > 0 and frame_report["boosted"] and frame_report["idle"],
            "Frames missing for the idle or boosted comparison")
    return dict(replay=False, owner_session=True, live_pair_verified=False, idle_verified=False,
                bursts=bursts, full_bursts=sum(b["full"] for b in bursts), open_tail=sum(b["open"] for b in bursts),
                full_before_up=sum(b["full"] and b["top_before_up"] for b in bursts),
                driver_gates_verified=True, contacts=log.count("nabu-gate:"),
                qualified_contacts=sum(t == c["moves"][0] for t, c in touches.items()),
                dark=dark, aligned=aligned, renewals=renewals, blocked_polls=busy,
                frames=frame_report, thermal=thermal, votes=votes, bw_table=table,
                kernel_sha256=manifest["files"]["kernel.macho"]["sha256"], captures=meta,
                merged_sha256=api["sha256"](raw).hexdigest(), baseline_hz=baseline,
                ufs_write=False, faults=0, thermal_samples=len(temps), peak_tenths=thermal["peak_tenths"],
                verdict=diag["verdict"], linked_swaps=len(diag["gpu_linked_swaps"]), input_reads=ft["input_reads"],
                posts=log.count("tl: p "))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    cli.add_argument("--captures", nargs="+", default=["live"])
    opts = cli.parse_args()
    print(json.dumps(check(opts.run, opts.kit, opts.captures), indent=2))
