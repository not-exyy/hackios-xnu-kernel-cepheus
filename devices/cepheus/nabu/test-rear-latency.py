#!/usr/bin/env python3
from pathlib import Path
import runpy
import unittest

report = runpy.run_path(str(Path(__file__).with_name("rear-latency.py")))["report"]


def sample(sensor, at):
    x = 26148 if sensor == 2 else 39386
    log = f"tl: p 3 0 {x} 47578 at {at}\n"
    for port, kind, delta in [(3-sensor,"stop",12000), (sensor,"start",66000),
                               (sensor,"raw",350000), (sensor,"first",361000)] + [
                                   (sensor, "next", 361000 + i*33000) for i in range(1,5)]:
        log += f"hakios: camera: cepheus: lens sensor={port} event={kind} us={at+delta}\n"
    return log


class TestLensLatency(unittest.TestCase):
    def test_overlapping(self):
        a,b = sample(2, 10000000),sample(1, 15000000)
        rows = report([b,a+b,a])
        self.assertEqual([r["target"] for r in rows], ["IMX481", "IMX586"])
        for row in rows:
            self.assertTrue(row["complete"])
            self.assertEqual(row["release_to_first_ms"], 361)
            self.assertEqual(row["stop_to_first_ms"], 349)
            self.assertEqual(row["next_intervals_ms"], [33]*4)

    def test_stale(self):
        a,b = sample(2, 10000000),sample(1, 12000000)
        for key in ["stop", "start", "raw", "first", "next"]:
            self.assertFalse(report([a.replace("event="+key,"lost")+b])[0]["complete"])
        self.assertFalse(report([a.replace("sensor=2", "sensor=1")])[0]["complete"])
        self.assertFalse(report([a.replace("tl: p 3","tl: p 1")]))


if __name__ == "__main__":
    unittest.main()
