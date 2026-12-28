#!/usr/bin/env python3
"""Offline regression checks for the long interactive kits. Never boots a device."""
import json
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent
check = runpy.run_path(str(HERE / "check-long.py"))
src, api, PLAN = check["src"], check["api"], check["PLAN"]
PACK = api["dcvs"]["helpers"]["kit"]
BASE = PACK["INPUT"]
LONG = BASE / "a640-interactive-long-replay-ro-kit"
OWNER = BASE / "a640-interactive-long-ro-kit"
GEN = "1cc3597d"
RATES, INDICES, IB = api["rates"], api["indices"], api["ib"]
WANTED = ("gpu=0 metal=1 adreno_native=7 a640_queue=1 a640_interactive=1 a640_touch_boost=1 "
          "ufs=2 ufs_native=0 ufs_write=0 root_apfs=ufs_darwin loader_return_after=0 "
          "gpu_lease_secs=300 gpu_lease_renew=1 thermal=2 osm_ui=1 touchscreen=1 touch_lat=1 "
          "ftm5_probe=2 ftm5_boost=1 ftm5_pre_power=1 cpufreq=0 ddr=0 buttons=1 haptic=0").split()
META = dict(sha256=src["SHA"], mode="driver-only", ui_injection=False, source=src["SOURCE"],
            contacts=[3, 4], events=80, cycles=40, blocks=8, series=3, session="long",
            lock_wake=16, renew_align=8, lead_rise_us=1600000, lead_fall_us=1880000)


def lease(op):
    return f"adreno-native: lease op={op} result=0 held=1 cx=6 mx=4 blocked=0 generation={GEN}"


def vote(seq, row, at, event, hot=520):
    ack, echo = (seq << 20) | 0x1031e, (seq << 20) | 0x41e
    hz = RATES[row] + (seq % 7) * 1000
    index = INDICES[row]
    return [f"nabu-dcvs: load seq={seq} row={row} ack={ack:#x} echo={echo:#x} verdict=0 "
            f"measured_hz={hz} hot={hot}/{hot - 2}",
            f"nabu-bw: vote seq={seq} row={row} index={index} ib_kbps={IB[index]}",
            f"nabu-interactive: seq={seq} row={row} at={at} event={event} fence=2"]


def synthetic(busy_blocks=(3,), skip_lock=(), skip_align=()):
    events = src["pair"]()
    out, order, last = [], 0, 0

    def add(t, text):
        nonlocal order, last
        out.append((t, order, text))
        order += 1
        last = max(last, t)

    renewals = [dict(at=25_000_000, done=25_000_300)]
    for _ in range(19):
        at = renewals[-1]["done"] + 30_000_500
        renewals.append(dict(at=at, done=at + 300))
    add(24_000_000, lease(1))
    add(24_100_000, lease(2))
    add(24_200_000, lease(2))
    for r in renewals:
        add(r["at"], lease(4))
        add(r["at"], f"nabu-lease: renew at={r['at']} done={r['done']}")
    add(24_500_000, "nabu-interactive: baseline seq=6 row=1 index=3 measured_hz=257002046")
    add(83_600_000, f"nabu-replay: armed trace={src['SHA']} long=1 blocks={PLAN['blocks']} series={PLAN['series']}")
    seq, cycles = 6, []

    def pair(kind, start, power0=None, block=1):
        nonlocal seq
        cycle = len(cycles) + 1
        at = start - 2000
        sample = at - 1000
        add(at, f"nabu-replay: begin cycle={cycle} kind={kind} block={block} at={at} sample={sample} hot=520 "
                f"cool_since={sample - 1505000}")
        if kind == "lock":
            add(power0, f"nabu-replay: power=0 at={power0} block={block}")
        actual = [(*e[:4], start + e[4] + 1000) for e in events]
        hints, contacts = src["model"]["expected"](actual, replay_moves=True, indexed_quiet_moves=set())
        # The driver logs every captured event after the timing loop, so the
        # stream order is begin, optional power-off, events, end.
        for i, (e, hint) in enumerate(zip(actual, hints)):
            add(start + 1_800_500 + i, f"nabu-replay: event={i} type={e[0]} at={e[-1]} hint={hint}")
        add(start + 1_801_000, f"nabu-replay: end cycle={cycle} events={len(events)} start={start}")
        up = start + 1_799_345 + 1000

        def hint_at(when):
            value = 0
            for e, hint in zip(actual, hints):
                if e[-1] <= when and hint:
                    value = hint
            return value

        rise = [start + 1_514_096 + 42_000 * k for k in range(4)]
        fall = [power0 + 15_000 + 42_000 * k for k in range(4)] if kind == "lock" else \
            [up + 38_000 + 42_000 * k for k in range(4)]
        rows = [2, 3, 4, 5, 4, 3, 2, 1]
        if kind != "off":
            for k, (row, when) in enumerate(zip(rows, rise + fall)):
                seq += 1
                for line in vote(seq, row, when, hint_at(when) if k < 4 else 0):
                    add(when, line)
        cycles.append(dict(cycle=cycle, kind=kind, block=block, start=start, begin_at=at))
        return start

    for block in range(1, PLAN["blocks"] + 1):
        base = renewals[2 + 2 * (block - 1)]["done"]
        aligned = renewals[3 + 2 * (block - 1)]
        add(base + 100, f"nabu-replay: block={block} base={base}")
        start = base + 1_520_000
        for _ in range(PLAN["series"]):
            pair("series", start, block=block)
            start += 4_820_000
        if block in skip_lock:
            add(base + 23_000_000, f"nabu-replay: skip block={block} kind=lock hot=548")
        elif block & 1:
            start = base + 22_020_000
            power0 = start + 1_710_295 + 50
            pair("lock", start, power0=power0, block=block)
            add(power0 + 50, "fb-te: paused with display off")
            wake = base + 25_000_500
        else:
            sleep = base + 22_000_500
            add(sleep, f"nabu-replay: power=0 at={sleep} block={block}")
            add(sleep + 50, "fb-te: paused with display off")
            pair("off", base + 22_520_000, block=block)
            wake = base + 26_500_500
        if block not in skip_lock:
            add(wake, f"nabu-replay: power=1 at={wake} block={block}")
            add(wake + 50, "fb-te: resuming after display wake")
        expected = base + 30_000_000
        fall = (block & 1) != 0
        lead = PLAN["lead_fall"] if fall else PLAN["lead_rise"]
        if block in skip_align:
            add(base + 27_000_000, f"nabu-replay: skip block={block} kind=align hot=540")
            add(aligned["done"] + 100, f"nabu-replay: renew block={block} done={aligned['done']}")
            continue
        add(base + 27_000_000, f"nabu-replay: align block={block} kind={'fall' if fall else 'rise'} "
                               f"lead={lead} expected={expected}")
        align_start = pair("align_fall" if fall else "align_rise", expected - lead + 100, block=block)
        if block in busy_blocks:
            add(aligned["at"] + 50, f"nabu-interactive-busy: at={aligned['at'] + 50}")
        # The thread prints the renewal record only after the pair returned.
        add(max(aligned["done"] + 100, align_start + 1_802_000),
            f"nabu-replay: renew block={block} done={aligned['done']}")
    done = renewals[17]["done"] + 100
    # Printed once the last aligned pair has returned.
    add(last + 100, f"nabu-replay: done blocks={PLAN['blocks']} pairs={len(cycles)} at={done}")
    end = renewals[-1]["done"] + 2_000_000
    for t in range(20_000_000, end, 1_000_000):
        add(t, f"tl: h at {t} hottest {490 + (t // 1_000_000 % 5) * 10} sensor 8 limit - asked - gpu 257")
    for i, (ready, shown, done_at) in enumerate([(68_794_304, 68_859_953, 68_875_175),
                                                  (88_078_000, 88_080_000, 88_092_000),
                                                  (170_000_000, 170_000_300, 170_012_000)], 1):
        add(ready, f"tl: v {i} ready {ready} shown {shown} done {done_at} composed {done_at - 2} "
                   f"target {shown + 11728} late 0 lead 2000 te 0 write {shown}")
    return "\n".join(text for _, _, text in sorted(out)) + "\n"


def verify(log):
    temps = api["rows"](check["TEMP"], log)
    cycles, blocks, done_at = check["parse_pairs"](log, temps)
    renewals = check["renewals_of"](log)
    busy = check["blocked"](log, renewals)
    baseline, votes = check["clocks"](log, cycles)
    groups = check["assign"](cycles, votes)
    check["transitions"](cycles, groups)
    layout = check["alignment"](cycles, groups, blocks, renewals, busy)
    wakes = check["panel_worker"](log, blocks)
    frame_report = check["frames"](log, votes)
    return dict(temps=temps, cycles=cycles, blocks=blocks, renewals=renewals, busy=busy, baseline=baseline,
                votes=votes, groups=groups, layout=layout, wakes=wakes, frames=frame_report, done_at=done_at)


owner = runpy.run_path(str(HERE / "check-long-owner.py"))


def owner_synthetic(rows3=(2, 3, 4, 3, 2, 1), paused_at=56_200_000, resumed_at=58_400_000, gap=None,
                    stale_last=False):
    out, order, last = [], 0, 0

    def add(t, text):
        nonlocal order, last
        out.append((t, order, text))
        order += 1
        last = max(last, t)

    renewals = [dict(at=25_000_000, done=25_000_300)]
    for _ in range(2):
        at = renewals[-1]["done"] + 30_000_500
        renewals.append(dict(at=at, done=at + 300))
    add(24_000_000, lease(1))
    add(24_100_000, lease(2))
    add(24_200_000, lease(2))
    for r in renewals:
        add(r["at"], lease(4))
        add(r["at"], f"nabu-lease: renew at={r['at']} done={r['done']}")
    add(24_500_000, "nabu-interactive: baseline seq=6 row=1 index=3 measured_hz=257002046")
    add(23_000_000, "cmdline: gpu=0 touchscreen=1 ftm5_probe=2")
    add(23_100_000, "ftm5: Linux probe ready, test")
    add(23_200_000, "ftm5: stage=boost_start driven_high=1 rt=01 asserted=1")
    add(29_901_000, "ftm5: contact 0 type 1 x 30000 y 40000")
    add(29_905_000, "tl: input read pid 12 consumed 1 samples at 29905000")
    add(29_906_000, "tl: i 1 posted 29900000 read 29905000 sent 29906000 (1 of 1 read) accepted 1")
    seq = 6

    def down(start):
        add(start - 100_000, f"tl: p 1 0 30000 40000 at {start - 100_000}")
        add(start - 60_000, f"tl: p 2 0 30000 38500 at {start - 60_000}")

    def up(at, first):
        add(at, f"tl: p 3 0 31000 40000 at {at}")
        add(at, f"nabu-gate: finger=0 up={at} first={first}")

    def burst(start, rows, hint=20_000, release=True, hold=0):
        nonlocal seq
        prev = 1
        when = start
        top_time = None
        down(start)
        for row in rows:
            seq += 1
            event = when - hint if row > prev else 0
            for line in vote(seq, row, when, event, hot=520):
                add(when, line)
            if row > prev:
                add(event, f"tl: p 2 0 30000 35000 at {event}")
                top_time = when
            prev = row
            when += gap if gap is not None else 42_000
            if row == max(rows):
                when += hold
        up(top_time + 1_000 if release else when + 100_000, start - hint)
        return seq

    burst(30_000_000, (2, 3, 4, 5, 4, 3, 2, 1))
    burst(54_960_000, (2, 3, 4, 5, 4, 3, 2, 1))
    add(renewals[1]["at"] + 50, f"nabu-interactive-busy: at={renewals[1]['at'] + 50}")
    # The third gesture is interrupted by the display going dark; the finger stays
    # down and the descent continues with zero event timestamps while the panel is off.
    rise = [55_900_000 + 42_000 * k for k in range(3)]
    fall = [56_242_000 + 42_000 * k for k in range(3)]
    down(rise[0])
    for when, row in zip(rise, (2, 3, 4)):
        seq += 1
        add(when - 20_000, f"tl: p 2 0 30000 35000 at {when - 20_000}")
        for line in vote(seq, row, when, when - 20_000, hot=520):
            add(when, line)
    add(paused_at, "fb-te: paused with display off")
    for when, row in zip(fall, (3, 2, 1)):
        seq += 1
        for line in vote(seq, row, when, 0, hot=520):
            add(when, line)
    add(resumed_at, "fb-te: resuming after display wake")
    up(resumed_at + 1_000, rise[0] - 20_000)
    if stale_last:
        # The finger stays on the glass without qualifying motion; the filter falls 250 ms later.
        burst(60_000_000, (2, 3, 4, 5, 4, 3, 2, 1), release=False, hold=250_000)
    else:
        burst(60_000_000, (2, 3, 4, 5, 4, 3, 2, 1))
    for t in range(26_000_000, 90_000_000, 1_000_000):
        if paused_at <= t <= resumed_at:
            continue
        add(t, f"fb-te: sample={t // 1_000_000} edge_us={t} period_us=16661")
    for t in range(20_000_000, 90_000_000, 1_000_000):
        add(t, f"tl: h at {t} hottest {500 + (t // 1_000_000 % 4) * 10} sensor 8 limit - asked - gpu 257")
    frames = [(1, 27_000_000, 27_000_400, 27_012_000), (2, 28_000_000, 28_000_400, 28_012_000),
              (3, 30_017_000, 30_020_000, 30_032_000), (4, 30_090_000, 30_093_000, 30_105_000),
              (5, 30_130_000, 30_133_000, 30_145_000), (6, 70_000_000, 70_000_400, 70_012_000)]
    for number, ready, shown, done in frames:
        add(ready, f"tl: v {number} ready {ready} shown {shown} done {done} composed {done - 2} "
                   f"target {shown + 11728} late 0 lead 2000 te 0 write {shown}")
    return "\n".join(text for _, _, text in sorted(out)) + "\n"


def owner_verify(log):
    temps = api["rows"](check["TEMP"], log)
    renewals = check["renewals_of"](log)
    busy = check["blocked"](log, renewals)
    baseline, votes = owner["votes_of"](log)
    dark = owner["dark_of"](log, votes)
    bursts = owner["bursts_of"](votes, owner["touches_of"](log), dark)
    aligned = owner["align"](votes, renewals, busy)
    frames = owner["frames_of"](log, votes)
    thermal = owner["thermal_of"](temps, votes, bursts)
    return dict(temps=temps, renewals=renewals, busy=busy, baseline=baseline, votes=votes, bursts=bursts,
                dark=dark, aligned=aligned, frames=frames, thermal=thermal)


class TestLongOwner(unittest.TestCase):
    def test_synthetic_owner_session(self):
        log = owner_synthetic()
        data = owner_verify(log)
        self.assertEqual(len(data["votes"]), 30)
        self.assertEqual(len(data["bursts"]), 4)
        self.assertEqual([b["full"] for b in data["bursts"]], [True, True, False, True])
        self.assertEqual(data["bursts"][2]["rows"], [2, 3, 4, 3, 2, 1])
        self.assertEqual(data["bursts"][2]["release_gap_us"], 258_000)
        self.assertEqual([b["trigger"] for b in data["bursts"]], ["release", "release", "dark", "release"])
        self.assertEqual(data["busy"], [55_000_850])
        self.assertEqual(len(data["aligned"]), 1)
        self.assertEqual((data["aligned"][0]["before_seq"], data["aligned"][0]["after_seq"]), (15, 16))
        self.assertEqual(data["aligned"][0]["wait_us"], 40_800)
        self.assertEqual(data["aligned"][0]["next_us"], 900)
        self.assertEqual(data["aligned"][0]["busy"], [55_000_850])
        self.assertEqual(len(data["dark"]), 1)
        self.assertEqual(data["dark"][0]["seqs"], [26, 27, 28])
        self.assertEqual(data["dark"][0]["window_us"], 3_000_000)
        self.assertEqual(data["frames"]["total"], 6)
        self.assertEqual(data["frames"]["idle"]["frames"], 3)
        self.assertEqual(data["frames"]["boosted"]["frames"], 3)
        self.assertEqual(data["frames"]["by_gpu_row"]["2"]["shown_ready_median_us"], 3000)
        self.assertEqual(data["frames"]["by_gpu_row"]["5"]["done_ready_median_us"], 15000)
        self.assertEqual(data["thermal"]["peak_tenths"], 530)
        self.assertEqual(data["thermal"]["during_bursts"]["samples"], 4)
        self.assertEqual(data["thermal"]["at_votes"]["5"], [520, 520])
        ft = api["touch"]["summarize"](log)
        self.assertTrue(ft["ready"] and ft["boost"] and ft["input_reads"] == 1 and not ft["errors"])

    def test_owner_physical_gate(self):
        ft = dict(cmdlines_seen=1, ready=True, boost=True, errors=[], rwtouch=False,
                  fifo={"pointer_packets": 0}, input_reads=3, physical_contact=True, input_linked=True,
                  matched_posts=1)
        good = "tl: p 1 0 1 2 at 5\ntl: p 3 0 1 2 at 10\nnabu-gate: finger=0 up=10 first=0\n"
        owner["physical_input"](good, ft)
        # The physical profile prints nabu-gate on every release; missing or malformed lines are rejected.
        for bad_log in (good.replace("nabu-gate: finger=0 up=10 first=0\n", ""),
                        good.replace("first=0", "first=2"), good.replace("up=10", "up=11"),
                        good + "nabu-gate: bad\n", good + "nabu-ui: physical=1\n",
                        "nabu-gate: finger=0 up=10 first=2\n", good + "nabu-rate: x\n"):
            with self.assertRaises(ValueError):
                owner["physical_input"](bad_log, ft)
        for key, value in (("ready", False), ("boost", False), ("errors", ["e"]), ("rwtouch", True),
                           ("input_reads", 0), ("fifo", {"pointer_packets": 1}),
                           ("physical_contact", False), ("input_linked", False), ("matched_posts", 0)):
            with self.assertRaises(ValueError):
                owner["physical_input"](good, dict(ft, **{key: value}))

    def test_owner_rejects(self):
        log = owner_synthetic()
        owner_verify(log)
        first = next(l for l in log.splitlines() if l.startswith("nabu-interactive: seq=7 "))
        # A rise without a fresh motion signal.
        self.assertRaises(ValueError, owner_verify, log.replace(
            first, first.rsplit(" event=", 1)[0] + " event=0 fence=2"))
        # A descent that still carries a motion signal.
        fall = next(l for l in log.splitlines() if l.startswith("nabu-interactive: seq=11 "))
        self.assertRaises(ValueError, owner_verify, log.replace(
            fall, fall.rsplit(" event=0 ", 1)[0] + " event=30000000 fence=2"))
        # A gesture rising while the panel timing worker is paused.
        self.assertRaises(ValueError, owner_verify, owner_synthetic(paused_at=55_800_000))
        # A resumed worker without a pause.
        self.assertRaises(ValueError, owner_verify, log.replace("fb-te: paused with display off\n", ""))
        # A jump over a GPU level.
        self.assertRaises(ValueError, owner_verify, owner_synthetic(rows3=(2, 3, 4, 3, 2, 1), gap=42_000).replace(
            "nabu-interactive: seq=24 row=3 at=55942000", "nabu-interactive: seq=24 row=4 at=55942000").replace(
            "nabu-dcvs: load seq=24 row=3", "nabu-dcvs: load seq=24 row=4").replace(
            "nabu-bw: vote seq=24 row=3 index=4", "nabu-bw: vote seq=24 row=4 index=6"))
        # Irregular cadence inside a burst.
        self.assertRaises(ValueError, owner_verify, owner_synthetic(gap=200_000))
        # Busy poll outside a renewal window.
        self.assertRaises(ValueError, owner_verify, log.replace("nabu-interactive-busy: at=55000850",
                                                                 "nabu-interactive-busy: at=40000000"))

    def test_owner_descent_triggers(self):
        # A finger held still on the glass: the descent follows 250 ms without motion.
        stale = owner_verify(owner_synthetic(stale_last=True))
        self.assertEqual(stale["bursts"][-1]["trigger"], "stale")
        self.assertGreaterEqual(stale["bursts"][-1]["touch_gap_us"], 250_000)
        log = owner_synthetic()
        # A different finger's release cannot explain a fall before the owning finger's UP.
        bad = log.replace("30127000", "30168001").replace(
            "tl: p 3 0 31000 40000 at 30168001",
            "tl: p 1 1 1 2 at 30115000\ntl: p 3 1 1 2 at 30127000\n"
            "nabu-gate: finger=1 up=30127000 first=0\ntl: p 3 0 31000 40000 at 30168001")
        with self.assertRaisesRegex(ValueError, "Descent without release"):
            owner_verify(bad)

    def test_owner_motion_and_return(self):
        log = owner_synthetic()
        data = owner_verify(log)
        touches = owner["physical_input"](log, api["touch"]["summarize"](log))
        # A fresh-looking timestamp is not sufficient. It must match an eligible MOVE.
        with self.assertRaisesRegex(ValueError, "fresh motion"):
            owner_verify(log.replace("event=29980000", "event=29980001"))
        with self.assertRaisesRegex(ValueError, "physical gate"):
            owner_verify(log.replace("first=29980000", "first=29980001"))
        truncated = owner["bursts_of"](data["votes"][:4], touches, [])
        self.assertTrue(truncated[0]["open"])
        self.assertFalse(truncated[0]["full"])
        # An UP while the first vote is in flight can yield a valid 2 -> 1 burst.
        short = [data["votes"][0], dict(data["votes"][1], row=1, event=0)]
        early = owner["touches_of"](log.replace("30127000", "29999000")
                                    .replace("tl: p 2 0 30000 35000 at 30022000\n", "")
                                    .replace("tl: p 2 0 30000 35000 at 30064000\n", "")
                                    .replace("tl: p 2 0 30000 35000 at 30106000\n", ""))
        result = owner["bursts_of"](short, early, [])
        self.assertEqual((result[0]["trigger"], result[0]["full"]), ("release", False))


class TestLongArtifacts(unittest.TestCase):
    def saved(self, kind):
        run = BASE / f"mi9-interactive-long-{kind}-20261224"
        if not run.exists():
            self.skipTest(f"Saved {kind} session not present")
        # Preserve the screen proof at live even though its log is redundant.
        captures = [rec.parent.name for rec in sorted(run.glob("*/capture.json"),
                    key=lambda p: json.loads(p.read_bytes())["finished_utc"])]
        self.assertEqual(check["full_capture"](run, captures), "live")
        raw, _ = api["joined"](run, captures)
        self.assertTrue(raw == api["joined"](run, [c for c in captures if c != "live"])[0])
        return run, captures, raw.decode()

    def test_saved_owner(self):
        run, captures, _ = self.saved("owner")
        report = owner["check"](run, OWNER, captures)
        self.assertEqual((report["contacts"], report["qualified_contacts"]), (661, 49))
        self.assertEqual((len(report["votes"]), len(report["bursts"]), report["open_tail"]), (340, 46, 0))
        self.assertEqual((report["full_bursts"], report["full_before_up"]), (35, 31))
        self.assertEqual((len(report["renewals"]), len(report["dark"]), report["aligned"]), (20, 4, []))

    def test_saved_replay_rejected(self):
        run, captures, log = self.saved("replay")
        with self.assertRaisesRegex(ValueError, "Mixed input"):
            check["check"](run, LONG, captures)
        # Diagnose independent failures without modifying the mixed log or its verdict.
        cycles, blocks, _ = check["parse_pairs"](log, api["rows"](check["TEMP"], log))
        _, votes = check["clocks"](log, cycles)
        groups = check["assign"](cycles, votes)
        check["transitions"](cycles, groups)
        renewals = check["renewals_of"](log)
        self.assertEqual((len(cycles), len(votes), len(renewals)), (30, 216, 20))
        with self.assertRaisesRegex(ValueError, "display pause/resume"):
            check["panel_worker"](log, blocks)
        failures = {}
        for block in blocks:
            if block["align_cycle"] is None:
                continue
            renewal = next(r for r in renewals if r["done"] == block["renew_done"])
            group = groups[block["align_cycle"] - 1]
            wait = renewal["at"] - max(v["us"] for v in group if v["us"] < renewal["at"])
            if wait > check["RENEW_ADJACENT_MAX"]:
                failures[block["block"]] = wait
        self.assertEqual(failures, {1: 21677, 5: 23029})

    def test_full_capture(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            run = Path(tmp)
            for name in ("ui-45", "live", "ui-600"):
                (run / name).mkdir()
            (run / "ui-45" / "screen.raw").write_bytes(b"")
            (run / "live" / "screen.raw").write_bytes(b"")
            # Log-only tails follow the full capture; the proof comes from the newest full one.
            self.assertEqual(check["full_capture"](run, ["ui-45", "live", "ui-600"]), "live")
            self.assertEqual(owner["full_capture"](run, ["ui-45", "live", "ui-600"]), "live")
            with self.assertRaises(ValueError):
                check["full_capture"](run, ["ui-600"])
            with self.assertRaises(ValueError):
                owner["full_capture"](run, ["ui-600"])

    def test_plan(self):
        self.assertEqual(PLAN, dict(blocks=8, series=3, lead_rise=1600000, lead_fall=1880000, pairs=40))
        inc = (HERE / "long-replay.inc").read_text()
        self.assertIn("#define LONG_BLOCKS 8", inc)

    def test_kits(self):
        apfs = runpy.run_path(str(HERE.parents[1] / "prepare-clock-root.py"))
        for kit, replay in ((OWNER, False), (LONG, True)):
            with self.subTest(kit=kit.name):
                manifest = json.loads((kit / "manifest.json").read_bytes())
                args = manifest["bootargs"]
                self.assertIs(manifest["automatic_ui_input"], False)
                self.assertIs(manifest["interactive_gpu"], True)
                self.assertIs(manifest["continuous_session"], True)
                self.assertEqual(replay, "input_replay" in manifest)
                self.assertEqual(replay, "a640_replay=1" in args.split())
                self.assertLessEqual(len(("loader_return_after=0 epoch=9999999999 " + args).encode()) + 124, 1023)
                # The loader prefix and the RX2 lease length are added at boot, not stored in the kit.
                self.assertTrue(set(WANTED) - {"loader_return_after=0", "gpu_lease_secs=300"} <= set(args.split()))
                self.assertFalse(any(arg.startswith(("a640_bench=", "a640_dcvs=", "a640_soak=",
                                                     "a640_physical=", "loader_return_after=")) for arg in args.split()))
                if replay:
                    self.assertEqual(manifest["input_replay"], META)
                kernel = check["proofs"]["checked"](kit / "kernel.macho", manifest["files"]["kernel.macho"])
                self.assertEqual(replay, b"nabu-replay:" in kernel)
                self.assertEqual(replay, b"a640_replay" in kernel)
                self.assertIn(b"nabu-lease: renew at=%llu done=%llu", kernel)
                self.assertIn(b"nabu-interactive-busy: at=%llu", kernel)
                self.assertEqual(replay, b"long=1 blocks=%u series=%u" in kernel)
                rc = apfs["read_root"](kit / "root.apfs")["/etc/rc"].data
                self.assertNotIn(b"rwtouch", rc)
                self.assertTrue(rc.endswith(b"exec /sbin/launchd.darwin\n"))
                record = json.loads((kit / "bt-root.json").read_bytes())
                self.assertEqual(PACK["digest"](rc), record["rc_sha256"])
                self.assertEqual(record["root_sha256"], manifest["files"]["root.apfs"]["sha256"])
                subprocess.run([sys.executable, HERE.parents[1] / "a640/run-metal.py", "--show", "--candidate",
                                kit / "launcher.json"], check=True, stdout=subprocess.DEVNULL)


class TestLongLog(unittest.TestCase):
    def test_hot_lock_skip(self):
        log = synthetic(busy_blocks=(), skip_lock=(3,), skip_align=(3,))
        data = verify(log)
        self.assertEqual(data["wakes"], 7)
        self.assertEqual(data["layout"]["aligned"], 7)
        self.assertEqual(data["blocks"][2]["skipped"], [("lock", 548), ("align", 540)])
        for hot in (-1, 535, 700):
            with self.assertRaisesRegex(ValueError, "thermal skip"):
                verify(log.replace("kind=lock hot=548", f"kind=lock hot={hot}"))
        with self.assertRaisesRegex(ValueError, "display pause/resume"):
            verify(log.replace("nabu-replay: skip block=3 kind=lock",
                               "fb-te: paused with display off\nfb-te: resuming after display wake\n"
                               "nabu-replay: skip block=3 kind=lock"))
        with self.assertRaisesRegex(ValueError, "Missing renewal coverage"):
            verify(synthetic(busy_blocks=(), skip_align=(1, 3, 5, 7)))

    def test_adjacency_limit(self):
        data = verify(synthetic())
        block = data["blocks"][0]
        before = block["aligned"]["before_seq"]
        vote = next(v for v in data["groups"][block["align_cycle"] - 1] if v["seq"] == before)
        def verify_wait(wait):
            vote["us"] = block["aligned"]["renewal_at"] - wait
            check["alignment"](data["cycles"], data["groups"], data["blocks"], data["renewals"], data["busy"])

        verify_wait(20_000)
        for wait in (20_001, 21_677, 23_029):
            with self.assertRaisesRegex(ValueError, f"wait={wait} us"):
                verify_wait(wait)

    def test_synthetic_session(self):
        log = synthetic()
        data = verify(log)
        self.assertEqual(len(data["cycles"]), PLAN["pairs"])
        self.assertEqual(len(data["blocks"]), PLAN["blocks"])
        self.assertEqual(len(data["votes"]), 8 * (PLAN["pairs"] - PLAN["blocks"] // 2))
        self.assertEqual(data["layout"], dict(first_renewal=2, aligned=8))
        self.assertEqual(len(data["renewals"]), 20)
        self.assertEqual(data["wakes"], 8)
        self.assertEqual(data["busy"], [data["renewals"][3 + 2 * 2]["at"] + 50])
        self.assertEqual(data["frames"]["total"], 3)
        self.assertEqual(sorted(data["frames"]["by_gpu_row"]), ["1", "3"])
        self.assertEqual(data["frames"]["by_gpu_row"]["1"]["frames"], 2)
        self.assertEqual(data["frames"]["by_gpu_row"]["3"]["frames"], 1)
        kinds = [c["kind"] for c in data["cycles"]]
        self.assertEqual(kinds[:6], ["series", "series", "series", "lock", "align_fall", "series"])
        self.assertEqual(kinds[6:11], ["series", "series", "off", "align_rise", "series"])
        self.assertTrue(all(c["votes"] == 0 for c in data["cycles"] if c["kind"] == "off"))
        for block in data["blocks"]:
            self.assertIsNotNone(block["aligned"])
            self.assertLessEqual(block["aligned"]["late_us"], 25000)
            self.assertLessEqual(block["aligned"]["wait_us"], 20000)
            self.assertGreater(block["aligned"]["next_us"], 0)
        lock = [c for c in data["cycles"] if c["kind"] == "lock"][0]
        self.assertLess(lock["power0"], lock["up"])
        self.assertGreater(lock["power0"], lock["start"] + 1700000)

    def test_rejects(self):
        log = synthetic()
        verify(log)
        bad = [
            log.replace("nabu-replay: armed trace=", "nabu-replay: armed x="),
            log.replace("nabu-replay: power=0 at=", "nabu-replay: power=0 x=", 1),
            log.replace("fb-te: paused with display off\n", "", 1),
            log.replace("fb-te: resuming after display wake\n", "", 1),
            log.replace("nabu-interactive-busy: at=", "nabu-interactive-busy: at=1", 1),
            # Renewal cadence: the second worker renewal is 1.5 ms late.
            log.replace("nabu-lease: renew at=55000800", "nabu-lease: renew at=55001800"),
        ]
        for text in bad:
            self.assertRaises(ValueError, verify, text)
        # Event timing beyond 20 ms.
        line = next(l for l in log.splitlines() if l.startswith("nabu-replay: event=10 "))
        at = int(line.split(" at=")[1].split()[0])
        self.assertRaises(ValueError, verify, log.replace(line, line.replace(f"at={at}", f"at={at + 25000}")))
        # A vote outside any pair window.
        self.assertRaises(ValueError, verify, log.replace(
            "nabu-replay: done blocks=8", "nabu-interactive: seq=999 row=2 at=999999999999 event=0 fence=2\n"
                                          "nabu-replay: done blocks=8"))
        # A transition recorded while the display is dark.
        off = next(l for l in log.splitlines() if "nabu-replay: begin cycle=4 " in l)
        when = int(off.split(" at=")[1].split()[0]) + 500000
        extra = "\n".join(vote(999, 2, when + 1000 * k, 0)[0] for k in range(1))
        self.assertRaises(ValueError, verify, log.replace(off, extra + "\n" + off))
        # The aligned pair starts after the allowed wake of the target instant.
        lines = log.splitlines()
        first = next(i for i, l in enumerate(lines) if "nabu-replay: begin cycle=5 " in l)
        last = next(i for i, l in enumerate(lines) if "nabu-replay: end cycle=5 " in l)
        shifted = list(lines)
        for i in range(first + 1, last + 1):
            line = lines[i]
            if line.startswith("nabu-replay: event="):
                key = " at="
                head, tail = line.split(key, 1)
                value, rest = tail.split(" ", 1)
                shifted[i] = f"{head}{key}{int(value) + 50000} {rest}"
            elif line.startswith("nabu-replay: end cycle=5 "):
                shifted[i] = line.replace(" start=", " start=", 1)
                head, value = shifted[i].rsplit(" start=", 1)
                shifted[i] = f"{head} start={int(value) + 50000}"
        self.assertRaises(ValueError, verify, "\n".join(shifted) + "\n")


if __name__ == "__main__":
    unittest.main()
