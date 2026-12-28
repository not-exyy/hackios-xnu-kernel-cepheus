#!/usr/bin/env python3
"""Verify physical port attribution, even with overlapping console snapshots."""
import hashlib
import json
from pathlib import Path
import runpy
import tempfile
import unittest

API = runpy.run_path(str(Path(__file__).with_name("rear-report.py")))


def session(sid, lens):
    spec = API["APP"]["SENSORS"][lens]
    chip, index = spec["chip"], spec["index"]
    w, h = spec["width"], spec["height"]
    n = ((w * 5 // 4 + 15) & ~15) * h
    return f"""camera: session {sid} start source=sensor sensor={chip} mode=0 size={w}x{h} settle=14
camera: the {lens} ({chip}) sensor's chip ID: 0x{spec['chip_id']} (as Android expects)
camera: session {sid} client=cameracaptured pid=99 full=60 client_full=60 seq=92 bytes={n} elapsed_ms=11000
hakios: camera: PrimaryScaler: the first picture given (1654x1240 420f)
hakios: camera: cepheus: still delivered chip={chip} sensor={index} seq=64 output=4032x3024 zoom=1.000
camera: session {sid} ended (closed) elapsed_ms=13000 done=101 last_seq=100 full=75 partial=1 errors=0 late=0 odd=0 idle=1
"""


class Switch(unittest.TestCase):
    def test_match_encoder_and_device_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = b"fixture data"
            sha = hashlib.sha256(data).hexdigest()
            (root / "camera-recording.mov").write_bytes(data)
            (root / "movie-events.log").write_text("hakios: Camera: movie finished error=0\n")
            (root / "camera-app-proof.json").write_text(json.dumps(dict(scenario="video", kernel_sha256="fixture",
                movie_export=dict(device_sha256=sha, expected_bytes=len(data)))))
            (root / "camera-video-proof.json").write_text(json.dumps(dict(decoded_frames=88, encoded_samples=88,
                codec="avc1", file=dict(bytes=len(data), sha256=sha))))
            row = dict(lens="ultrawide", primary=True, movie_start=True, avc_samples=60, avc_written_min=60)
            result = dict(kernel_sha256="fixture", sessions=[row])
            check = API["verified_movie"]
            self.assertEqual(check(root, result), "ultrawide")
            for key, bad in (("primary", False), ("movie_start", False), ("avc_written_min", 0), ("avc_samples", 89)):
                self.assertIsNone(check(root, dict(result, sessions=[dict(row, **{key: bad})])))
            self.assertIsNone(check(root, dict(result, sessions=[row, dict(row, lens="main")])))
            # Extra render calls require matching final sensor counters. The
            # sink itself can never have written more than the MOV contains.
            late = dict(row, avc_samples=120, recording=dict(final=True, raw_reads=123, pool_skipped=3))
            self.assertEqual(check(root, dict(result, sessions=[late])), "ultrawide")
            for bad in (dict(late, avc_written_min=120), dict(late, avc_samples=180),
                        dict(late, recording=dict(late["recording"], final=False))):
                self.assertIsNone(check(root, dict(result, sessions=[bad])))
            (root / "camera-recording.mov").write_bytes(data[::-1])
            self.assertIsNone(check(root, result))

    def test_main_video_profile(self):
        log = session(4, "main").replace("4000x3000", "4000x2250").replace("bytes=15024000", "bytes=11268000")
        parse = API["APP"]["sessions"]
        self.assertFalse(parse(log)[0]["physical"])
        self.assertEqual(parse(log, main_video=True)[0]["cameracaptured_full_min"], 60)
        self.assertFalse(parse(session(4, "main"), main_video=True)[0]["physical"])

    def test_prefetch_timing(self):
        timing = ("hakios: camera: timing: 60 frames in 3.60 s (16.7 a second); a frame: waiting 0.0 ms, "
                  "read 6.3, statistics 0.1, focus 4.5; pictures on 4.1 cores (27.1 ms of processor a picture); "
                  "PrimaryScaler 48.3 ms x 60, SecondaryScaler 0.0 x 0, StillImage 0.0 x 0\n")
        render = "hakios: camera: cepheus: prefetched RAW frames 60/60, render 46.0 ms per frame\n"
        summary = API["movie_timing"](timing + render.replace("60/60", "4/60") + timing + render)
        self.assertEqual(summary["windows"], 1)
        self.assertEqual(summary["period_ms"], 60.0)
        self.assertEqual(summary["render_wall_ms"], 46.0)

    def test_round_trip(self):
        main, ultra, back = session(4, "main"), session(5, "ultrawide"), session(6, "main")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "kit-manifest.json").write_text(json.dumps(dict(
                camera_sensor="main", camera_probe="camera-app", files={"kernel.macho": {"sha256": "fixture"}})))
            a, b = [root / f"camera-{t}s" / "kernel.log" for t in (218, 251)]
            for p in (a, b):
                p.parent.mkdir()
            a.write_text(main + ultra)
            b.write_text(ultra + back)
            report = API["collect"](root)
            self.assertTrue(report["photo_round_trip"])
            self.assertIsNone(report["sessions"][0]["focus_changes"])
            a.write_text(main.replace("camera: session 4 ended",
                "hakios: camera: focus: the lens at 696 after 11 moves (sharpness 0.1)\ncamera: session 4 ended") + ultra)
            self.assertEqual(API["collect"](root)["sessions"][0]["focus_changes"], 11)
            self.assertEqual([len(s["photos"]) for s in report["sessions"]], [1, 1, 1])
            work = ("hakios: camera: stream: the graph starts the stream (format 1)\n"
                    "hakios: camera: timing: 60 frames in 4.0 s; PrimaryScaler 45.9 ms x 60, SecondaryScaler 0.0 x 0")
            reopened = back.replace("hakios: camera: PrimaryScaler: the first picture given (1654x1240 420f)", work)
            b.write_text(ultra + reopened)
            again = API["collect"](root)
            self.assertTrue(again["photo_round_trip"])
            self.assertFalse(again["sessions"][-1]["primary"])
            trace = ("hakios: camera: cepheus: lens sensor=1 event=first us=805\n"
                     "hakios: camera: cepheus: recording sensor=1 raw=270 missing=23 "
                     "max_gap_us=99800 pool_skipped=37 final=1")
            b.write_text(ultra + reopened.replace(work, trace))
            status = API["collect"](root)["sessions"][-1]
            self.assertTrue(status["primary"])
            self.assertEqual(status["recording"]["pool_skipped"], 37)
            b.write_text(ultra + reopened.replace(work, trace.replace("sensor=1", "sensor=2")))
            self.assertFalse(API["collect"](root)["photo_round_trip"])
            for before, after in [("45.9", "0.0"), ("x 60", "x 0"), ("graph starts", "graph stops"),
                                  ("still delivered", "still failed")]:
                b.write_text(ultra + reopened.replace(before, after))
                self.assertFalse(API["collect"](root)["photo_round_trip"])
            for before, after in (("zoom=1.000", "zoom=2.000"), ("0x0481", "0x0586"),
                                  ("sensor=2", "sensor=1"), ("PrimaryScaler", "StillImage"),
                                  ("source=sensor", "source=pattern"), ("bytes=15188992", "bytes=15024000")):
                with self.subTest(before=before):
                    a.write_text(main + ultra.replace(before, after))
                    b.write_text(back)
                    self.assertFalse(API["collect"](root)["photo_round_trip"])


if __name__ == "__main__":
    unittest.main()
