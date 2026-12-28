#!/usr/bin/env python3
"""Offline checks for matched windows, including mixed clocks and lost evidence."""
from pathlib import Path
import runpy
import unittest

helpers = runpy.run_path(str(Path(__file__).with_name("check-bench.py")))
ui = helpers["ui"]


def fixture(locked=False):
    # A model only. One software gesture every 2 s and six writes in every
    # window, with both directions and increments in the middle block.
    log = []
    sid = 0
    for i in range(1, 23):
        down = i * 2000000
        left = i % 2 == 1
        x, y, z = (59637, 5898, 2160) if left else (5898, 59637, 63375)
        log.append(f"nabu-ui: down={i} at={down-1}")
        points = [(1,x,45875,0),(2,33000,45875,100000),(2,y,45875,230000),(3,z,45875,238000)]
        if locked:
            bottom = 64880
            top = 64224 if i in (9, 17) else 54394
            points = [(1,32768,bottom,0)]
            points.extend((2,32768,bottom - (bottom-top)*min(j,24-j)//12,j*16000)
                          for j in range(1,25))
            points.append((3,32768,bottom,400000))
        for kind, coord, height, dt in points:
            at = down + dt
            log.append(f"tl: p {kind} 0 {coord} {height} at {at}")
            log.append(f"tl: input read pid 3 consumed 1 samples at {at+1}")
            log.append(f"tl: i {kind} posted {at} read {at+1} sent {at+2} accepted 1")
        for j in range(9 if 11 <= i <= 16 else 6):
            sid += 1
            at = down + 15000 + j * 21000
            log.append(f"tl: s {sid} at {at-10000}")
            log.append(f"tl: v {sid} ready {at-8000} shown {at-7000} done {at} "
                       f"composed {at} target {at} late 0 lead 2000 te 0 write {at-7000}")
    log.append("tl: h at 46000000 hottest 510 sensor 5 limit - asked - gpu 257")
    votes = [dict(phase=5 if i < 4 else 6, row=r, seq=17+i,
                  us=(18000000 if i < 4 else 34000000) + 60000 * (i+1))
             for i, r in enumerate(helpers["PATH"])]
    samples = [(0,1,1,257000000,450,0), (5,5,34000000,585000000,500,130)]
    return "\n".join(log), votes, samples


class UITests(unittest.TestCase):
    def setUp(self):
        self.log, self.votes, self.samples = fixture()

    def check(self):
        return ui(self.log, self.votes, self.samples, True)

    def test_matched(self):
        data = self.check()
        self.assertTrue(data["frequency_verified"])
        self.assertEqual((data["low"]["frames"], data["high"]["frames"]), (36, 54))
        self.assertAlmostEqual(data["change_percent"], 50, delta=.02)
        self.assertEqual(data["low_all"]["frames"], 48)

    def test_locked(self):
        log, votes, samples = fixture(True)
        data = ui(log, votes, samples, True, True)
        self.assertTrue(data["frequency_verified"])
        self.assertEqual(data["active_change_percent"], 50)
        self.assertEqual(data["scenario"], "vertical_return")
        with self.assertRaises(ValueError):
            ui(log.replace("32768 54394", "32768 55100"), votes, samples, True, True)
        with self.assertRaises(ValueError):
            ui(log, votes, samples, True, False)

    def test_guard_during_ramp(self):
        steps = self.votes[:2]+self.votes[6:]
        samples = self.samples[:1]+[(5,3,18180000,427000000,583,0)]
        result = helpers["observed"](self.log, steps, samples)
        self.assertFalse(result["complete"])
        self.assertIsNone(result["change_percent"])
        with self.assertRaises(ValueError):
            helpers["observed"](self.log, steps, self.samples)

    def test_guard_before_ramp(self):
        log = self.log + "\n" + "\n".join(
            f"nabu-ui: seen={i} row=1 at={i*2000000+20} hot=590 fence=4" for i in range(1,23))
        log += "\nnabu-rest: phase=6 at=18050000 seq=16 fence=4 hot=590"
        samples = self.samples[:1]+[(5,1,18040000,257000000,590,4)]
        skipped = helpers["observed"](log, [], samples)
        self.assertEqual(skipped["skipped_at_257"]["frames"], 54)
        self.assertIsNone(skipped["change_percent"])
        self.assertIsNone(helpers["fps"]["measure"](log)["change_percent"])
        with self.assertRaises(ValueError):
            helpers["observed"](log.replace("seen=13 row=1", "seen=13 row=5"), [], samples)
        with self.assertRaises(ValueError):
            ui(log, [], samples, True)

    def test_interleaved(self):
        message = "nabu-ui: seen=11 row=1 at=22000005 hot=520 fence=72\n"
        log = self.log.replace("accepted 1", "acc"+message+"epted 1", 1)
        self.assertTrue(ui(log, self.votes, self.samples, True)["valid"])
        with self.assertRaises(ValueError):
            ui(log.replace("epted 1", "epted 0", 1), self.votes, self.samples, True)

    def test_thermal_exit_before_first_pair(self):
        self.votes[4]["us"] = 19100000
        self.samples[-1] = (5,5,19000000,585000000,590,11)
        data = helpers["observed"](self.log, self.votes, self.samples)
        self.assertFalse(data["complete"])
        self.assertIsNone(data["high"])
        self.assertIsNone(data["low"])

    def test_live_marker_and_active_clock(self):
        track = dict(down={"posted_us": 100000}, up={"posted_us": 336000})
        ft = dict(ready=True, boost=True, errors=[], fifo_accepted_tracks=[track], rwtouch=[])
        log = ("nabu-ui: physical-only seq=16 row=1\n"
               "nabu-ui: physical=1 at=99995\nnabu-ui: physical=3 at=335995")
        steps = [dict(phase=8 if i < 4 else 9, row=row, us=117000+42000*i,
                      event=100000+42000*i if i < 4 else 0, hz=helpers["rates"][row])
                 for i, row in enumerate(helpers["PATH"])]
        check = helpers["gesture_evidence"]
        self.assertTrue(check(log, steps, ft, True)["verified_585"])
        with self.assertRaises(ValueError):
            check(log.replace("physical=1", "down=1"), steps, ft, True)
        self.assertFalse(check(log.replace("physical=1", "unknown"), steps, ft, True)["verified"])
        self.assertFalse(check(log, [], ft, True)["verified"])
        self.assertFalse(check(log, steps[:-1], ft, True)["verified"])
        tap = "nabu-ui: physical=1 at=99995\nnabu-ui: physical=3 at=109995"
        early = [{**v, "event": 109995} if v["phase"] == 8 else v for v in steps]
        tap_ft = dict(ft, fifo_accepted_tracks=[dict(down=track["down"], up=dict(posted_us=110000))])
        after = helpers["one_gesture"](tap, early, tap_ft)
        self.assertTrue(after["post_release"])
        self.assertFalse(after["verified"])
        steps[0]["event"] = 1
        self.assertFalse(check(log, steps, ft, True)["verified"])

    def test_warmup_is_not_a_paired_trial(self):
        log, votes, samples = fixture(True)
        votes[4]["us"] = 21100000
        samples[-1] = (5,5,21000000,585000000,583,11)
        data = helpers["observed"](log, votes, samples, True)
        self.assertFalse(data["complete"])
        self.assertIsNone(data["change_percent"])
        self.assertEqual(data["exploratory"]["high"]["actions"], [10])
        self.assertEqual(data["exploratory"]["low"]["frames"], 36)
        with self.assertRaises(ValueError):
            ui(log, votes, samples, True, True)

    def test_hot(self):
        self.samples[-1] = (5,5,20000000,585000000,585,15)
        self.votes[4]["us"] = 20100000
        with self.assertRaises(ValueError):
            self.check()

    def test_missing_moves_or_swaps(self):
        for old in ("tl: v 20 ", "tl: i 3 posted 10238000 ", "nabu-ui: down=12 "):
            with self.subTest(old=old), self.assertRaises(ValueError):
                ui(self.log.replace(old, "lost "), self.votes, self.samples, True)

    def test_intermixed_physical(self):
        self.log += "\nnabu-ui: physical=1 at=22050000"
        with self.assertRaises(ValueError):
            self.check()

    def test_mid_flick_change(self):
        self.votes[4]["us"] = 32300000
        with self.assertRaises(ValueError):
            self.check()


if __name__ == "__main__":
    unittest.main()

