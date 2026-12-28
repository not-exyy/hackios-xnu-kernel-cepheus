#!/usr/bin/env python3
"""Offline checks for the Mi 9 GPU test profiles. No USB access."""
from pathlib import Path
import runpy
import unittest

HERE = Path(__file__).resolve().parent
checker = runpy.run_path(str(HERE / "check-dcvs.py"))
packer = checker["helpers"]


class ProfileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        _, cls.base = packer["kit"]["reference"]()

    def test_timed_profiles(self):
        for touch, sweep, boost in [(False, False, False), (False, True, False),
                                    (True, False, False), (True, True, False), (True, False, True)]:
            words = packer["diagnostic_args"](self.base, touch, sweep, boost).split()
            self.assertTrue({"thermal=1", "ufs_write=0", "cpufreq=0", "ddr=0", "buttons=0",
                             "battery=0", "haptic=0", "adreno_native=7"}.issubset(words))
            self.assertIn(f"touchscreen={int(touch)}", words)
            self.assertIn(f"a640_dcvs={1 + int(touch)}", words)
            self.assertEqual("a640_sweep=5" in words, sweep)
            self.assertEqual("a640_touch_boost=1" in words, boost)
            self.assertEqual("ftm5_boost=1" in words, touch)
            self.assertNotIn("gpu_lease_renew=1", words)
            self.assertNotIn("osm_ui=1", words)

    def test_bandwidth(self):
        profile = packer["diagnostic_args"](self.base, bandwidth=True).split()
        self.assertTrue({"a640_dcvs=1", "ddr=0", "ufs_write=0", "touchscreen=0", "thermal=1",
                         "cpufreq=0", "a640_bw=1"}.issubset(profile))
        for mode in ("touch", "sweep", "boost"):
            with self.assertRaises(ValueError):
                packer["diagnostic_args"](self.base, **{mode: True, "bandwidth": True})

    def test_incompatible_modes(self):
        for touch, sweep in [(False, False), (False, True), (True, True)]:
            with self.assertRaises(ValueError):
                packer["diagnostic_args"](self.base, touch, sweep, True)

    def test_bench(self):
        make = packer["diagnostic_args"]
        args = make(self.base, True, False, True, True, True).split()
        self.assertTrue({"a640_bench=1", "a640_bw=1", "a640_dcvs=2", "a640_touch_boost=1",
                         "touchscreen=1", "touch_lat=1", "thermal=1", "ufs_write=0"}.issubset(args))
        for invalid in [(False, False, False, True), (True, True, True, True),
                        (True, False, True, False), (True, False, False, True)]:
            with self.assertRaises(ValueError):
                make(self.base, *invalid, bench=True)
        cmds = packer["bench_commands"]()
        self.assertEqual(cmds.count(b"flick "), 22)
        self.assertEqual(cmds.count(b" 0.91 0.70 0.09 0.70 "), 10)
        self.assertEqual(cmds.count(b" 0.09 0.70 0.91 0.70 "), 10)
        self.assertNotIn(b" tap ", cmds)
        physical = make(self.base, True, False, True, True, True, physical=True).split()
        self.assertIn("a640_physical=1", physical)
        self.assertEqual([x for x in physical if x.startswith("ftm5_trace=")], ["ftm5_trace=512"])
        self.assertIn("ftm5_trace=96", args)
        with self.assertRaises(ValueError):
            make({"bootargs": self.base["bootargs"].replace("ftm5_trace=96", "ftm5_trace=512")},
                 True, False, True, True, True, physical=True)
        with self.assertRaises(ValueError):
            make(self.base, True, False, True, True, True, True, True)
        with self.assertRaises(ValueError):
            make(self.base, physical=True)
        self.assertIn(b"wait 157 flick ", packer["bench_commands"](True))
        self.assertIn("a640_ui_only=1", make(self.base, True, False, True, True, True, True))
        with self.assertRaises(ValueError):
            make(self.base, ui_only=True)

    def test_long_load(self):
        make = packer["diagnostic_args"]
        args = dict(touch=True, boost=True, bandwidth=True, bench=True, long_load=True)
        words = make(self.base, **args).split()
        self.assertIn("a640_soak=180", words)
        self.assertIn("ufs_write=0", words)
        for key in ("ui_only", "physical", "sweep"):
            with self.assertRaises(ValueError):
                make(self.base, **args, **{key: True})
        with self.assertRaises(ValueError):
            make(self.base, long_load=True)

    def test_locked(self):
        cmds = packer["bench_commands"](True, True)
        self.assertEqual(cmds.count(b"zigzag "), 22)
        self.assertEqual(cmds.count(b"0.83 192 1 16"), 20)
        self.assertIn(b"wait 205 zigzag 0.50 0.99 0.98", cmds)
        self.assertIn(b"wait 215 zigzag 0.50 0.99 0.98", cmds)
        self.assertNotIn(b"flick", cmds)
        with self.assertRaises(ValueError):
            packer["bench_commands"](False, True)

    def test_unexpected_settings(self):
        for override in ["ufs_write=1", "a640_sweep=4", "a640_touch_boost=1", "ftm5_boost=0",
                         "ftm5_pmic=0", "touchscreen=0", "ddr=1", "a640_nabu=1"]:
            with self.assertRaises(ValueError):
                packer["diagnostic_args"]({"bootargs": self.base["bootargs"] + " " + override},
                                          True, False, True)

    def test_touch_gate(self):
        votes = [{"sequence": 7, "row": 2}, {"sequence": 8, "row": 1}, {"sequence": 9, "row": 2}]
        rows = ["nabu-dcvs: baseline row=1 measured_hz=257000000 hot=400",
                "nabu-dcvs: boot seq=7 row=2 ack=0x61031e echo=0x70041e verdict=0 measured_hz=345000000 hot=400/400",
                "nabu-dcvs: boot seq=8 row=1 ack=0x71031e echo=0x80041e verdict=0 measured_hz=257000000 hot=400/400",
                "nabu-dcvs: policy window_us=25000 busy_ticks=0 peak_ticks=0 from=1 to=2",
                "nabu-dcvs: load seq=9 row=2 ack=0x81031e echo=0x90041e verdict=0 measured_hz=345000000 hot=400/400",
                "nabu-input: seq=9 event_us=1000 poll_us=25000 measured_us=43000 row=2"]
        log = "\n".join(rows)
        check = checker["validate_policy"]
        self.assertFalse(check(log, votes, 2, 32, True))
        for bad in [log.replace("event_us=1000", "event_us=0"), log.replace("poll_us=25000", "poll_us=800"),
                    log.replace("poll_us=25000 measured_us=43000", "poll_us=251000 measured_us=271000"),
                    log.replace("measured_us=43000", "measured_us=23000"), log.replace("input: seq=9", "input: seq=8")]:
            with self.assertRaises(ValueError):
                check(bad, votes, 2, 32, True)
        with self.assertRaises(ValueError):
            check("\n".join(rows[:-1]), votes, 2, 32, False)


if __name__ == "__main__":
    unittest.main()
