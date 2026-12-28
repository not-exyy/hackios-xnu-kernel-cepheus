#!/usr/bin/env python3
"""Offline tests for incoming 720p frames and the pinned split firmware."""
from pathlib import Path
import runpy
import unittest

here = Path(__file__).resolve().parent
sample = runpy.run_path(str(here / "verify-venus-input.py"))["samples"]
fw = runpy.run_path(str(here / "venus-firmware.py"))
log = ("hakios: cameracaptured: venus-input: sample=60 420v strides=1280,1344 "
       "bytes=1417216 pack_us=1320 rows=1080/1080 rc=0 software=1\n")


class Check(unittest.TestCase):
    def test_duplicates(self):
        rows = sample([log, log.replace("sample=60", "sample=1") + log])
        self.assertEqual([frame["seq"] for frame in rows], [1, 60])

    def test_settings_marker(self):
        intro = "venus-input: sample=1 unsupported fourcc=0\n"
        settings = "AVC input=1 1280x720 codec=avc1 attached=1\n"
        for record in (intro, intro.replace("unsupported fourcc=0", "no_image=1")):
            skipped = {}
            self.assertEqual(sample([record + settings + log], skipped), sample([log]))
            self.assertEqual(skipped["1"], record.strip())
            for wrong in (record, record.replace("sample=1 ", "sample=60 ") + settings,
                          record + settings + log.replace("sample=60", "sample=1")):
                with self.assertRaises(ValueError):
                    sample([wrong + log])

    def test_two_startup_markers(self):
        intro = ("venus-input: sample=1 no_image=1\nAVC input=1 1280x720 codec=avc1 attached=1\n"
                 "venus-input: sample=2 unsupported fourcc=0\nAVC input=2 1280x720 codec=avc1 attached=0\n")
        start = "hakios: Camera: movie started\n"
        skipped = {}
        self.assertEqual(sample([intro + start + log], skipped), sample([log]))
        self.assertEqual(list(skipped), ["1", "2"])
        for bad in (start + intro, intro.replace("input=2", "input=3"),
                    intro.replace("sample=2", "sample=3"), intro.replace("fourcc=0", "fourcc=0xff")):
            with self.assertRaises(ValueError):
                sample([bad + log])

    def test_reject(self):
        for before, after in (("1280", "800"), ("1080/", "1079/"), ("rc=0", "rc=-2"),
                              ("1417216", "1382400"), ("software=1", "software=0"),
                              ("1320", "1319")):
            with self.assertRaises(ValueError):
                sample([log, log.replace(before, after)])

    def test_stock_files(self):
        if not fw["DIRECTORY"].exists():
            self.skipTest("local Xiaomi firmware not installed")
        data = fw["load"]()
        for name in data:
            with self.assertRaises(ValueError):
                fw["validate"]({**data, name: data[name][:-1]})


if __name__ == "__main__":
    unittest.main()
