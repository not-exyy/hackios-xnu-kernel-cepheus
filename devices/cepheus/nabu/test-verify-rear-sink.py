#!/usr/bin/env python3
"""Offline tests for the rear camera sink-to-MOV comparison."""
from fractions import Fraction
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("verify-rear-sink.py")
API = runpy.run_path(str(SCRIPT))
compare = API["compare"]


def atom(tag, body):
    return struct.pack(">I4s", 8 + len(body), tag) + body


def movie(fixed=False, ctts=None, mdhd=0, scale=600, codec=b"avc1", duplicate=False,
          lengths=(59, 61), count=120):
    # A stale index in mdat and a non-video track must both be ignored.
    mdat = atom(b"mdat", atom(b"stsz", bytes(12)) + bytes(40000))
    audio = atom(b"trak", atom(b"mdia", atom(b"hdlr", bytes(8) + b"soun")))
    header = atom(b"mdhd", bytes([mdhd]) + bytes(19 if mdhd else 11) + struct.pack(">I", scale))
    desc = atom(b"stsd", struct.pack(">II", 0, 1) + atom(codec, bytes(78)))
    sizes = b"" if fixed else b"".join(struct.pack(">I", 101 + i) for i in range(120))
    stsz = atom(b"stsz", struct.pack(">III", 0, 101 if fixed else 0, count) + sizes)
    stts = atom(b"stts", struct.pack(">6I", 0, 2, lengths[0], 20, lengths[1], 40))
    offsets = b""
    if ctts is not None:
        offsets = atom(b"ctts", struct.pack(">II", ctts << 24, 2)
                       + struct.pack(">IiIi", 59, 10, 61, -20 if ctts else 30))
    table = atom(b"stbl", desc + stts + offsets + stsz)
    media = header + atom(b"hdlr", bytes(8) + b"vide") + atom(b"minf", table)
    video = atom(b"trak", atom(b"mdia", media))
    return mdat + atom(b"moov", audio + video + (video if duplicate else b""))


def observations(fixed=False, shift=0):
    # The first milestone uses the original clock epoch and a different scale.
    return {1: (101, Fraction(280)),
            60: (101 if fixed else 160, 280 + Fraction(59 * 20 + shift, 600)),
            120: (101 if fixed else 220, 280 + Fraction(59 * 20 + 60 * 40 + shift, 600))}


def line(n):
    size, pts = observations()[n]
    return (f"hakios: cameracaptured: movie sink video={n} type=0x61766331 "
            f"bytes={size} pts={pts.numerator}/{pts.denominator}\n")


class Sink(unittest.TestCase):
    def test_interleaved_framebuffer_diagnostic(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            row = (b"hakios: cameracaptured: movie sink video=1500 type=0x61766331 "
                   b"bytes=7150 pts=284207621916/1000000000\n")
            (folder/"venus-released.raw").write_bytes(b"MiniIOMobileFramebuffer: 0 pauses" + row)
            self.assertEqual(API["milestones"](folder), {1500: (7150, Fraction(284207621916, 10**9))})
            (folder/"movie-final.raw").write_bytes(row.replace(b"7150", b"7151"))
            with self.assertRaisesRegex(ValueError, "Conflicting"):
                API["milestones"](folder)

    def test_tables(self):
        for fixed in (True, False):
            for version in (0, 1):
                report = compare(movie(fixed=fixed, mdhd=version), observations(fixed=fixed))
                self.assertEqual(report["matched_indices"], [1, 60, 120])
                self.assertEqual(report["max_pts_error_ms"], 0)
                self.assertEqual(report["encoded_samples"], 120)

    def test_composition_offsets(self):
        for version, shift in ((0, 20), (1, -30)):
            data = movie(ctts=version)
            self.assertTrue(compare(data, observations(shift=shift))["has_ctts"])
            with self.assertRaisesRegex(ValueError, "relative PTS"):
                compare(data, observations())

    def test_exact_tolerance(self):
        for sign in (-1, 1):
            self.assertTrue(compare(movie(), observations(shift=sign))["verified"])
            with self.assertRaisesRegex(ValueError, "relative PTS"):
                compare(movie(), observations(shift=sign * Fraction(1001, 1000)))

    def test_missing_extra_or_incorrect_milestones(self):
        for n in (1, 60, 120):
            records = observations()
            size, pts = records.pop(n)
            if n == 120:
                self.assertFalse(compare(movie(), records)["verified"])
            else:
                with self.assertRaises(ValueError):
                    compare(movie(), records)
            records[n] = (size + 1, pts)
            with self.assertRaisesRegex(ValueError, "size differs"):
                compare(movie(), records)
        for n in (0, 61, 180):
            records = observations()
            records[n] = records[60]
            with self.assertRaises(ValueError):
                compare(movie(), records)

    def test_corrupt_or_unexpected_tables(self):
        for data in (movie()[:-1], movie().replace(b"mdat", b"free"), movie(duplicate=True), movie(codec=b"hvc1"),
                     movie(lengths=(59, 60)), movie(lengths=(59, 62)),
                     movie(lengths=(0, 120)), movie(count=121), movie(scale=0),
                     movie(mdhd=2), movie(ctts=2)):
            with self.assertRaises(ValueError):
                compare(data, observations())

    def test_short_clip_and_partial_tail(self):
        records = observations(fixed=True)
        del records[120]
        data = movie(fixed=True, count=119, lengths=(59, 60))
        self.assertEqual(compare(data, records)["samples_after_last_milestone"], 59)
        with self.assertRaisesRegex(ValueError, "cannot compare"):
            compare(movie(fixed=True, count=59), {1: records[1]})

    def test_incomplete_prefix_is_checked_before_diagnosing_a_missing_tail(self):
        data = movie(fixed=True, count=257, lengths=(59, 198))
        records = observations(fixed=True)
        report = compare(data, records)
        self.assertFalse(report["verified"])
        self.assertTrue(report["incomplete_tail"])
        self.assertEqual(report["expected_milestones"], 5)
        self.assertEqual(report["matched_indices"], [1, 60, 120])
        self.assertEqual(report["last_matched_index"], 120)
        self.assertEqual(report["first_missing_index"], 180)
        self.assertEqual(report["last_expected_index"], 240)
        self.assertEqual(report["missing_indices"], [180, 240])
        self.assertEqual(report["samples_after_last_milestone"], 137)
        self.assertIsNone(compare(data, {1: records[1]})["max_pts_error_ms"])
        with self.assertRaisesRegex(ValueError, "relative PTS"):
            compare(data, observations(fixed=True, shift=2))
        records[60] = (100, records[60][1])
        with self.assertRaisesRegex(ValueError, "size differs"):
            compare(data, records)

    def test_command_and_overlapping_logs(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            (folder / "camera-recording.mov").write_bytes(movie())
            log = folder / "camera-140s" / "kernel.log"
            log.parent.mkdir()
            log.write_text(line(1) + line(60) + "hakios: cameracaptured: AVC samples=180 mean_render_us=2000\n")
            console = folder / "movie-console.raw"
            console.write_text(line(60) + line(120))

            def run():
                result = subprocess.run([sys.executable, str(SCRIPT), str(folder)],
                                        capture_output=True, text=True)
                return result.returncode, json.loads(result.stdout)

            status, report = run()
            self.assertEqual(status, 0)
            self.assertEqual(report["matched_milestones"], 3)
            console.write_text("later console output\n")
            status, report = run()
            self.assertEqual(status, 1)
            self.assertFalse(report["verified"])
            self.assertTrue(report["incomplete_tail"])
            self.assertEqual(report["matched_milestones"], 2)
            self.assertEqual(report["matched_indices"], [1, 60])
            self.assertEqual(report["missing_indices"], [120])
            final = folder / "movie-final.raw"
            final.write_text(line(60) + line(120))
            status, report = run()
            self.assertEqual(status, 0)
            self.assertTrue(report["verified"])
            self.assertEqual(report["matched_indices"], [1, 60, 120])
            final.write_text(line(60).replace("bytes=160", "bytes=159") + line(120))
            status, report = run()
            self.assertEqual(status, 1)
            self.assertIn("Conflicting", report["error"])
            final.unlink()
            for bad in (line(60).replace("bytes=160", "bytes=159"), line(120).replace("0x61766331", "0x0"),
                        line(1).replace("/1", "/0"), ""):
                console.write_text(bad + (line(120) if bad else ""))
                status, report = run()
                self.assertNotEqual(status, 0)
                self.assertFalse(report["verified"])


if __name__ == "__main__":
    unittest.main()
