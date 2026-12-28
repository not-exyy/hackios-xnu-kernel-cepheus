#!/usr/bin/env python3
"""Offline boundary tests for contact matching, separate from RX2 evidence."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import runpy
import unittest
from unittest.mock import patch

checker = runpy.run_path(str(Path(__file__).with_name("check-filtered.py")))
analyze = checker["analyze"]
bench = checker["api"]
touch = bench["touch"]


def fixture(drift=0, tap_us=100000, hot=520, accepted=True, at=3100000,
            event=3070000, returned=3600000, ready=500000, drift_y=0,
            replacement=None, sha="test", swipe_y=3050, high=False):
    tap, swipe, up = 1000000, 3000000, 3500000
    events = [(1, 0, 50, 50, tap), (2, 0, 50 + drift, 50 + drift_y, tap + 20000),
              (3, 0, 50 + drift, 50 + drift_y, tap + tap_us), (1, 0, 50, 50, swipe),
              (2, 0, 50, 300, 3020000), (2, 0, 50, swipe_y, 3070000),
              (3, 0, 50, swipe_y, up)]
    tracks = [(tap, tap + tap_us), (swipe, up)]
    ft = dict(errors=[], fifo_accepted_tracks=[
        dict(down=dict(posted_us=start), up=dict(posted_us=end), posted_events=3 if start == tap else 4)
        for start, end in tracks if accepted or start == swipe])
    hz = [0, 257000000, 345000000, 427000000, 499200000, 585000000]
    top = 5 if high else 2
    votes = [dict(seq=15 + row, phase=8, event=event, row=row, us=at + (row - 2) * 40000,
                  hz=hz[row], fence=99) for row in range(2, top + 1)]
    for row in range(top - 1, 0, -1):
        votes.append(dict(seq=17 + len(votes), phase=9, event=0, row=row,
                          us=returned - (row - 1) * 30000, hz=hz[row], fence=99))
    active = [v for v in votes if v["phase"] == 8 and v["us"] <= up]
    cycle = dict(verified=at <= up, returned=True, start_us=swipe, end_us=up,
                 active_hz=[v["hz"] for v in active], active_585=any(v["row"] == 5 for v in active),
                 returned_us=returned)
    out = dict(votes=votes, touch=dict(open_cycle=[], cycles=[cycle]), kernel_sha256=sha)
    log = f"nabu-ui: physical-only seq=16 row=1 at={ready} hot=520\n"
    if sha == "test":
        log += f"nabu-gate: finger=0 up={tap + tap_us} first=0\n"
        log += f"nabu-gate: finger=0 up={up} first=3070000\n"
    log += f"nabu-rest: phase=9 at={returned + 12} seq={votes[-1]['seq']} fence=99 hot=520\n"
    for t in (550000, 1050000, 1550000, 2550000, 3550000):
        log += f"tl: h at {t} hottest {hot if t == 1050000 else 520} sensor 1 limit - asked - gpu 257\n"
    if replacement:
        log = log.replace(*replacement)
    return analyze(log, out, ft, events)


def fifo_log(limit, truncated=False):
    """Generate an offline controller/input stream with UP at or beyond the cap."""
    lines = [f"cmdline: touchscreen=1 a640_dcvs=2 a640_bench=1 a640_physical=1 ftm5_trace={limit}",
             "ftm5: Linux probe ready, SYS F1 verified",
             "ftm5: stage=boost_start driven_high=1 rt=01",
             "nabu-ui: physical-only seq=16 row=1 at=500000 hot=520",
             "tl: h at 800000 hottest 520 sensor 1 limit - asked - gpu 257"]
    def point(number, kind, y, at):
        if number <= limit:
            lines.append(f"ftm5: fifo ui {number} pending=0: {kind}3 01 00 "
                         f"{(y & 15) << 4:02x} {y >> 4:02x} 00 00 00")
        if kind in (1, 3):
            lines.append(f"nabu-ui: physical={kind} at={at-10}")
        lines.extend([f"tl: p {kind} 0 0 {y*65535//2339} at {at}",
                      f"tl: input read pid 69 consumed 1 samples at {at+10}",
                      f"tl: i {kind} posted {at} read {at+10} sent {at+20} accepted 1"])
    point(1, 1, 0, 1000000)
    point(2, 3, 0, 1100000)
    lines.extend(["nabu-gate: finger=0 up=1100000 first=0",
                  "tl: h at 1800000 hottest 520 sensor 1 limit - asked - gpu 257"])
    point(3, 1, 0, 3000000)
    point(4, 2, 10, 3020000)
    last = limit + int(truncated)
    for i in range(5, last):
        point(i, 2, 100 + i, 3070000 + (i-5)*420000//(last-5))
    point(last, 3, 100 + last-1, 3500000)
    lines.extend(["nabu-gate: finger=0 up=3500000 first=3070000",
                  "nabu-rest: phase=9 at=3600012 seq=24 fence=99 hot=520"])
    return "\n".join(lines)


def fifo_report(log):
    ft = touch["summarize"](log)
    events = bench["rows"](touch["POST"], log)
    out = fixture(high=True)
    out["touch"] = bench["gesture_evidence"](log, out["votes"], ft, True)
    return analyze(log, out, ft, events)


class TestFIFO(unittest.TestCase):
    def test_interleaved_move(self):
        # The interrupted send is for packet 4. Packet 5 can be posted by
        # the kernel before the send line finishes. Neither counter may slip.
        original = fifo_log(512)
        sent = "tl: i 2 posted 3020000 read 3020010 sent 3020020 (1 of 1 read, 7 moves skipped so far) accepted 1"
        basic = "tl: i 2 posted 3020000 read 3020010 sent 3020020 accepted 1"
        post = next(s for s in original.splitlines() if s.endswith(" at 3070000"))
        rate = "nabu-rate: phase=8 seq=26 row=3 at=3020040 event=3020000 fence=1623"
        for inner, cut in ((post, 1), (rate, sent.index("ed 1"))):
            with self.subTest(inner=inner):
                normalized = (original.replace(basic + "\n", "") if inner == post else
                              original.replace(basic, rate + "\n" + sent))
                if inner == post:
                    normalized = normalized.replace(post, post + "\n" + sent)
                broken = normalized.replace(inner + "\n" + sent, sent[:cut] + inner + "\n" + sent[cut:])
                raw = broken.split("\n")
                view, splits = touch["separate_input_lines"](raw, 0)
                self.assertEqual(len(splits), 1)
                self.assertEqual(splits[0]["prefix_bytes"], cut)
                self.assertEqual("\n".join(raw), broken)
                self.assertEqual("\n".join(view), normalized)
                self.assertTrue(fifo_report(broken)["strict_pair_585"])
                for changed in (broken.replace(sent[cut:], sent[cut:-1] + "0", 1),
                                broken.replace(sent[cut:], sent[cut:-1], 1),
                                broken.replace(inner, inner + " junk", 1),
                                broken.replace("posted 3020000", "posted 3020001", 1),
                                broken.replace("sent 3020020", "sent 4020020", 1)):
                    self.assertNotEqual(changed, broken)
                    self.assertIsNone(fifo_report(changed)["strict_pair_585"])

    def test_ui_caps(self):
        for limit in (96, 512):
            with self.subTest(limit=limit):
                full = fifo_report(fifo_log(limit))
                self.assertTrue(full["touch"]["full_fifo_585"])
                self.assertTrue(full["strict_pair_585"])
                prefix = fifo_report(fifo_log(limit, truncated=True))
                self.assertEqual(prefix["touch"]["fifo_prefix_clock"]["fifo_range"], [3, limit])
                self.assertFalse(prefix["touch"]["full_fifo_585"])
                self.assertIsNone(prefix["strict_pair_585"])

    def test_ui_numbering(self):
        log = fifo_log(512)
        for before, after in (("fifo ui 97 ", "fifo ui 96 "), ("fifo ui 512 ", "fifo ui 513 "),
                              ("fifo ui 511 ", "missing "), ("pending=0:", "pending=2:"),
                              ("ftm5_trace=512", "ftm5_trace=96"),
                              ("ftm5_trace=512", "ftm5_trace=512 ftm5_trace=96"),
                              ("ftm5_trace=512", "ftm5_trace=513"), ("a640_physical=1", ""),
                              ("a640_bench=1", ""), ("a640_dcvs=2", "a640_dcvs=1")):
            with self.subTest(before=before, after=after):
                broken = touch["summarize"](log.replace(before, after, 1))
                self.assertTrue(broken["errors"])
                self.assertFalse(broken["fifo_accepted_tracks"])
        early_stop = fifo_report(fifo_log(96, True).replace("trace=96", "trace=512"))
        self.assertIsNone(early_stop["touch"]["fifo_prefix_clock"])
        self.assertIsNone(early_stop["strict_pair_585"])

    def test_ui_incomplete_move(self):
        # A continuous numbering sequence alone cannot validate a missing
        # MOVE: a pending data packet is not the posted touch sample.
        bad = fifo_log(512).replace("fifo ui 97 pending=0", "fifo ui 97 pending=1")
        self.assertIsNone(fifo_report(bad)["strict_pair_585"])


class TestReplayIsolation(unittest.TestCase):
    def test_profile(self):
        guard = bench["check_input_source"]
        words = "a640_physical=1 a640_bench=1 ftm5_trace=512 a640_replay=1".split()
        line = "nabu-replay: begin"
        manifest = {"input_replay": True}
        guard(False, {}, words[:-1], "")
        guard(True, manifest, words, line)
        for meta, args, data in ((manifest, words[:-1], ""), ({}, words, ""),
                                 ({}, words[:-1], line), (manifest, words, line)):
            with self.subTest(meta=meta, args=args, data=data), self.assertRaises(ValueError):
                guard(False, meta, args, data)
        for i in range(len(words)):
            with self.subTest(missing=words[i]), self.assertRaises(ValueError):
                guard(True, manifest, words[:i] + words[i+1:], line)
        for meta, data in (({}, line), ({"input_replay": False}, line), (manifest, "")):
            with self.assertRaises(ValueError):
                guard(True, meta, words, data)

    def replay(self, extra="", write=False, fault=False, **options):
        # Isolate I/O only. Run the normal clock, thermal and FTM5 checks in memory.
        helpers = bench["dcvs"]["helpers"]
        files = {"cepheus-ufs-loader.img": {"sha256": helpers["LOADER_HASH"]},
                 "kernel.macho": {"sha256": "test"}}
        manifest = dict(files=files, input_replay={"test": True}, continuous_session=False,
                        return_after_seconds=265, lease_seconds=300)
        cmd = ("a640_bw=1 a640_dcvs=2 a640_queue=1 ufs_write=0 gpu=0 metal=1 adreno_native=7 "
               "touchscreen=1 cpufreq=0 ddr=0 haptic=0 autounlock=0 buttons=0 thermal=1 "
               "gpu_lease_secs=300 loader_return_after=265 a640_bench=1 a640_touch_boost=1 "
               "a640_physical=1 a640_replay=1 ftm5_trace=512 " +
               " ".join(w for w in helpers["TOUCH"] if not w.startswith("ftm5_trace=")))
        proof = dict(kernel_cmdline=cmd, evidence_verified=True, fence=dict(expected=1, observed=1),
                     ufs=dict(root_mount_verified=True, write_window=write, watcher_registered=False),
                     readback="0x600dc0de", client_submissions=[],
                     diagnostic=dict(verdict="ca_compositor_verified", gpu_linked_swaps=[1],
                                     refused=[], faulted_submissions=[1] if fault else []))
        log = "\n".join(["cmdline: " + cmd, "ufs-and-owner-verified=1 gpu-verified=1",
                         "nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4",
                         "runtime adopted touchscreen=1 RPMh handoff serialized",
                         "ftm5: Linux probe ready, SYS F1 verified",
                         "ftm5: stage=boost_start driven_high=1 rt=01",
                         "ftm5: fifo early 1 pending=0: 43 05 01 00 00 00 00 01",
                         "-rwxr-xr-x 1 51216 /hakios/bin/rwtouch",
                         "tl: h at 500000 hottest 520 sensor 5 limit - asked - gpu 257",
                         "nabu-replay: begin", extra])
        benchmark = bench["benchmark"]
        with patch.object(Path, "read_bytes", return_value=json.dumps(manifest).encode()), \
                patch.dict(bench["bw"]["table"], verify_dtb=lambda: {"dtb_sha256": "test"}), \
                patch.dict(bench["bw"], verify_load=lambda *_: {}), \
                patch.dict(bench["proofs"], summarize=lambda *a, **kw: proof), \
                patch.dict(benchmark.__globals__, joined=lambda *_: (log.encode(), []),
                           gesture_evidence=lambda *_: self.fail("Replay was treated as physical input")):
            return benchmark(Path("."), Path("."), "live", replay=True, **options)

    def test_isolated_replay(self):
        result = self.replay()
        self.assertIsNone(result["touch"])
        self.assertTrue(result["replay"])
        self.assertEqual(result["peak_tenths"], 520)
        for marker in ("tl: p 1", "nabu-gate: finger=0", "nabu-ui: physical=1 at=1",
                       "$ /hakios/bin/rwtouch 1 2", "rwtouch", "nabu-ui: down=1 at=1",
                       "ftm5: fifo ui 1 pending=0: 13 01 00 00 00 00 00 00",
                       "ftm5: fifo early 2 pending=0: 23 02 00 00 00 00 00 00",
                       "ftm5: contact 0 type 1 x 1 y 1", "ftm5: failed=1",
                       "tl: h at 600000 hottest 700 sensor 1", "nabu-dcvs: aborted"):
            with self.subTest(marker=marker), self.assertRaises(ValueError):
                self.replay(marker)
        for opt in ("need_ui", "need_touch", "report_coverage", "write", "fault"):
            with self.subTest(opt=opt), self.assertRaises(ValueError):
                self.replay(**{opt: True})


class TestControls(unittest.TestCase):
    def test_strict_pair(self):
        data = fixture(high=True)
        expected = dict(tap=1, swipe=2, active_585=True)
        self.assertEqual(data["strict_pair_585"], expected)
        self.assertEqual(data["contacts"][1]["before_up_585_us"], 280000)
        self.assertIsNone(data["contacts"][0]["before_up_585_us"])
        self.assertEqual(fixture(high=True, at=3379999)["strict_pair_585"], expected)
        self.assertEqual(data["verified_pair"], expected)
        for case in (dict(high=False), dict(high=True, at=3380000), dict(high=True, at=3380001),
                     dict(high=True, drift=400), dict(high=True, accepted=False),
                     dict(high=True, hot=560), dict(high=True, sha=next(iter(checker["LEGACY_X"])))):
            with self.subTest(case=case):
                self.assertIsNone(fixture(**case)["strict_pair_585"])

    def test_strict_neighbors(self):
        tap, swipe = fixture(high=True)["contacts"]
        mid = dict(tap, quiet_tap_confirmed=False)
        strict = checker["strict_pair_585"]
        for seq in ([], [tap], [swipe, tap], [tap, mid, swipe],
                    [dict(tap, fifo_accepted=False), swipe],
                    [tap, dict(swipe, fifo_accepted=False)],
                    [tap, dict(swipe, swipe_confirmed=False)]):
            self.assertIsNone(strict(seq, True))
        self.assertIsNotNone(checker["paired"]([tap, mid, swipe]))
        self.assertEqual(strict([tap, mid, swipe, tap, swipe], True),
                         dict(tap=4, swipe=5, active_585=True))

    def test_no_contact_cli(self):
        main = checker["main"]
        def no_contacts(*args):
            raise ValueError("No physical contacts recorded")
        errors = StringIO()
        with patch.dict(main.__globals__, check=no_contacts), redirect_stderr(errors):
            with self.assertRaises(SystemExit) as exc:
                main(["run", "--kit", "kit", "--captures", "live", "--require-pair-585"])
        self.assertEqual(exc.exception.code, 2)
        self.assertIn("No physical contacts recorded", errors.getvalue())

    def test_strict_cli(self):
        main = checker["main"]
        args = ["run", "--kit", "kit", "--captures", "live", "--require-pair"]
        for high in (True, False):
            data = fixture(high=high)
            output = StringIO()
            with patch.dict(main.__globals__, check=lambda *a: data), redirect_stdout(output):
                main(args)
                self.assertEqual(json.loads(output.getvalue())["verified_pair"], data["verified_pair"])
                if high:
                    main(args + ["--require-pair-585"])
                else:
                    with redirect_stderr(StringIO()), self.assertRaises(SystemExit) as exc:
                        main(args + ["--require-pair-585"])
                    self.assertEqual(exc.exception.code, 2)

    def test_pair(self):
        data = fixture(tap_us=150000, drift=383, hot=559)
        self.assertEqual(data["verified_pair"], dict(tap=1, swipe=2, active_585=False))
        self.assertEqual(data["contacts"][1]["latency_us"], [100000])
        self.assertEqual(data["contacts"][1]["return_after_up_us"], 100000)
        self.assertTrue(data["driver_gates_verified"])
        self.assertFalse(data["cool_drift_control"])

    def test_inconclusive(self):
        for case in (dict(tap_us=150001), dict(drift=384), dict(hot=560),
                     dict(accepted=False), dict(ready=1100000), dict(at=3500001),
                     dict(returned=3400000)):
            with self.subTest(case=case):
                self.assertIsNone(fixture(**case)["verified_pair"])

    def test_panel_normalization(self):
        for size, threshold in ((1080, 384), (2340, 192)):
            axis = [x * 65535 // (size - 1) for x in range(size)]
            self.assertLess(max(b - a for a, b in zip(axis, axis[6:])), threshold)
            self.assertGreaterEqual(min(b - a for a, b in zip(axis, axis[7:])), threshold)

    def test_ineligible(self):
        for t in (1000000, 1020000, 1100000, 3000000, 3020000):
            with self.subTest(event=t), self.assertRaisesRegex(ValueError, "eligible MOVE"):
                fixture(event=t)

    def test_drift_control(self):
        x64 = 64 * 65535 // 1079
        y64 = 64 * 65535 // 2339
        data = fixture(drift=x64, drift_y=y64, tap_us=250000)
        self.assertEqual(data["contacts"][0]["max_delta_px"], [64, 64])
        self.assertTrue(data["contacts"][0]["quiet_drift_confirmed"])
        self.assertTrue(data["cool_drift_control"])
        self.assertFalse(data["cool_tap_control"])
        self.assertIsNone(data["verified_pair"])
        for case in (dict(drift=65 * 65535 // 1079), dict(drift_y=65 * 65535 // 2339),
                     dict(drift=x64, tap_us=250001), dict(drift=x64, hot=560),
                     dict(drift=x64, accepted=False), dict(tap_us=200000)):
            with self.subTest(case=case):
                self.assertFalse(fixture(**case)["cool_drift_control"])

    def test_decisions(self):
        for broken in (("up=1100000", "up=1100001"), ("finger=0", "finger=1"),
                       ("first=0", "first=1020000"), ("first=3070000", "first=0"),
                       ("nabu-gate: finger=0 up=1100000 first=0\n", ""),
                       ("nabu-gate:", "nabu-gate: nabu-gate:")):
            with self.subTest(case=broken), self.assertRaisesRegex(ValueError, "physical gate"):
                fixture(replacement=broken)

    def test_returns(self):
        for broken in (("phase=9", "phase=8"), ("seq=18", "seq=19"),
                       ("fence=99", "fence=98"), ("3600012", "3599999"),
                       ("nabu-rest:", "")):
            with self.subTest(case=broken), self.assertRaisesRegex(ValueError, "physical return"):
                fixture(replacement=broken)
        for seq, phase in ((18, 8), (17, 9)):
            vote = dict(seq=seq, phase=phase, row=2)
            with self.assertRaisesRegex(ValueError, "physical vote sequence"):
                checker["validate_votes"]("", [vote])

    def test_legacy(self):
        for sha, dx in checker["LEGACY_X"].items():
            data = fixture(sha=sha, drift=dx - 1, swipe_y=242)
            self.assertTrue(data["cool_tap_control"])
            self.assertFalse(data["driver_gates_verified"])
            self.assertFalse(fixture(sha=sha, drift=dx)["cool_tap_control"])


if __name__ == "__main__":
    unittest.main()
