#!/usr/bin/env python3
"""Offline tests for the Mi 9 Camera RAM job and the cam=5 evidence reader."""
from base64 import b64encode
from hashlib import sha256
from pathlib import Path
import runpy
import struct
import tempfile
import unittest
import zlib


HERE = Path(__file__).resolve().parent
API = runpy.run_path(str(HERE / "prepare-camera-app.py"))
KIT = HERE.parents[2] / "build/cepheus-nabu/a640-camera-frame-verified-ro-kit-20261226"

# Synthetic values. The physical sequence, full reads, per-client milestones
# and primary scaler deliveries are deliberately different.
SESSION = """camera: session 2 start source=sensor sensor=S5K3T1 mode=1 size=2592x1940 settle=19
camera: session 2 client=cameracaptured pid=68 full=60 client_full=60 seq=84 bytes=6301120 elapsed_ms=2865
hakios: camera: PrimaryScaler: the first picture given (4032x3024 420f)
hakios: camera: stream: stop (61 frames, 47 pictures given)
camera: session 2 ended (closed) elapsed_ms=3123 done=92 last_seq=86 full=61 partial=1 errors=0 late=0 odd=0 idle=1
camera: the frames for Darwin stopped (closed): 92 done, 86 given, 0 written over
camera: loader stop drained=1 wait_ms=0
"""


class SustainedVideo(unittest.TestCase):
    def test_warmup_only_delays_start(self):
        normal = API["VIDEO_JOB"]
        warm = API["WARM_VIDEO_JOB"]
        self.assertIn("wait 66 tap 0.50 0.828", normal)
        self.assertNotEqual(warm, normal)
        self.assertEqual(normal.replace("wait 17 tap", "wait 57 tap", 1), warm)
        for job in (normal, warm):
            self.assertTrue(API["evidence"]("$ " + job + "\n")["job_started"])


class ThreeMovies(unittest.TestCase):
    def test_schedule(self):
        for seconds in (12, 66, 130):
            first, second = API["three_movies"](seconds).splitlines()
            for job in (first, second):
                self.assertLessEqual(len(job.split()), 63)
                self.assertTrue(job.endswith(" &"))
            self.assertEqual(first.count("tap 0.50 0.828"), 4)
            self.assertEqual(second.count("tap 0.50 0.828"), 2)
            self.assertIn("tap 0.399 0.726", first)
            self.assertIn("tap 0.86 0.935", second)
        with self.assertRaises(ValueError):
            API["three_movies"](600)

    def test_hal_interval(self):
        measure = runpy.run_path(str(HERE / "venus-trio.py"))["microphone"]
        one = b"mic: Tavil HAL sec=40 frames=1918512 nonzero=1799775 peak=385 skipped=0 dry=4 errors=0\n"
        two = b"mic: Tavil HAL sec=50 frames=2398752 nonzero=2253217 peak=385 skipped=0 dry=4 errors=0\n"
        close = b"venus-app: close frames=3866 reason=stream\n"
        result = measure(one + two + close + one)
        self.assertTrue(result["active"])
        self.assertEqual(result["seconds_observed"], 10)
        self.assertEqual(result["frames_delivered"], 480240)
        self.assertEqual(result["short_reads_delta"], 0)
        self.assertFalse(measure(one + close + two)["active"])
        self.assertFalse(measure(one + one)["active"])
        self.assertFalse(measure(two + one)["active"])
        self.assertFalse(measure(one + two.replace(b"errors=0", b"errors=1"))["active"])
        self.assertFalse(measure(one + two.replace(b"2253217", b"1799775"))["active"])

    def test_rolling_console(self):
        timeline = runpy.run_path(str(HERE / "venus-trio.py"))["timeline"]
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            data = b"static" + b"a" * 8191 + b"b"
            second = b"static" + data[-8192:] + b"x"
            for index, content in enumerate([data, second]):
                path = folder / f"camera-{index}/kernel.log"
                path.parent.mkdir()
                path.write_bytes(content)
            self.assertEqual(timeline(folder)[0], data + b"x")
            for bad in (second[8:], second + second):
                path.write_bytes(bad)
                with self.assertRaises(ValueError):
                    timeline(folder)

    def test_independent_sha256(self):
        parts = runpy.run_path(str(HERE / "venus-trio.py"))["parts"]
        def parse(data):
            return parts(data, dict(expected_bytes=len(data), device_sha256=sha256(data).hexdigest()))
        for clips in ([b"abc", b"d", b"ef"], [b"abc", b"", b"ef"]):
            header = struct.pack("<8s3Q", b"VNTRIO01", *map(len, clips))
            hashes = b"".join(sha256(c).digest() if c else bytes(32) for c in clips)
            data = header + hashes + b"".join(clips)
            self.assertEqual(parse(data), clips)
            for bad in (data[1:], data + b"x", data[:-1] + b"z", data[:32] + bytes(96) + data[128:]):
                with self.assertRaises(ValueError):
                    parse(bad)


class PreviewReflection(unittest.TestCase):
    def setUp(self):
        self.verify = runpy.run_path(str(HERE / "run-camera.py"))["verify_calibration"]
        self.left = dict(square=True, upright=True, dot_top_left=True, dot_top_right=False)
        self.right = dict(self.left, dot_top_left=False, dot_top_right=True)
        self.samples = {f"movie_{second}s": self.left for second in range(1, 4)}
        self.samples["camera-206s"] = self.right
        self.result = dict(portrait_transform=True, calibration=self.samples)

    def test_preview_only(self):
        self.verify(self.result, True, "test")
        self.samples["camera-208s"] = self.left
        with self.assertRaisesRegex(ValueError, "camera-208s"):
            self.verify(self.result, True, "test")
        self.samples["camera-206s"] = self.left
        self.verify(self.result, False, "legacy kit")

    def test_reject_reflected_movie(self):
        self.samples["movie_2s"] = self.right
        with self.assertRaisesRegex(ValueError, "movie_2s"):
            self.verify(self.result, True, "test")
        self.samples["movie_2s"] = self.left
        self.result["portrait_transform"] = False
        with self.assertRaisesRegex(ValueError, "transform"):
            self.verify(self.result, True, "test")

    def test_require_screen_and_movie(self):
        for name in list(self.samples):
            with self.subTest(name=name):
                sample = self.samples.pop(name)
                with self.assertRaisesRegex(ValueError, "Missing"):
                    self.verify(self.result, True, "test")
                self.samples[name] = sample


class MovieTransport(unittest.TestCase):
    def test_torn_rows_and_short_tail(self):
        api = runpy.run_path(str(HERE / "camera-clip.py"))
        movie = api["Movie"]()
        row = api["ROW"]
        data = bytes(range(251)) * 45
        digest = sha256(data).hexdigest()
        rows = [data[i:i + row] for i in range(0, len(data), row)]

        def record(kind, index, payload):
            header = f"VCLIP1 {kind} {digest} {index} {zlib.crc32(payload):08x} "
            return header.encode() + b64encode(payload) + b"\n"

        descriptor = f"{digest} {len(data)} {len(rows)} 1\n".encode()
        movie.read(b"VCLIP1 B " + descriptor)
        for group, start in enumerate(range(0, len(rows), api["GROUP"])):
            parity = 0
            for index, chunk in enumerate(rows[start:start + api["GROUP"]], start):
                parity ^= int.from_bytes(chunk, "little")
                if index not in (0, 1, len(rows) - 1):
                    movie.read(record("D", index, chunk))
            movie.read(record("P", group, parity.to_bytes(row, "little")))
        movie.read(b"VCLIP1 E " + descriptor)
        self.assertIsNone(movie.contents())  # Two missing rows in the first group.
        movie.read(record("D", 1, rows[1]))
        self.assertEqual(movie.contents(), data)
        self.assertEqual(movie.repaired, 2)


class CameraApp(unittest.TestCase):
    def test_long_ultrawide(self):
        job = API["ULTRA_SUSTAINED_JOB"]
        main = API["MAIN_RETURN_JOB"]
        self.assertIn("tap 0.399 0.726 wait 6 tap 0.601 0.726 wait 7 tap 0.50 0.828 wait 66 tap 0.50 0.828", main)
        self.assertTrue(API["evidence"]("$ " + main + "\n")["job_started"])
        self.assertIn("tap 0.399 0.726 wait 13 tap 0.50 0.828 wait 66 tap 0.50 0.828", job)
        self.assertEqual(job.replace("wait 66 tap", "wait 16 tap"), API["ULTRA_VIDEO_JOB"])
        self.assertTrue(API["evidence"]("$ " + job + "\n")["job_started"])

    def test_rc_gesture_word_limit(self):
        # init/init.c counts the program and trailing "&" in argv[64].
        # One slot is reserved for NULL.
        for name, job in API.items():
            if name == "JOB" or name.endswith("_JOB"):
                with self.subTest(scenario=name):
                    self.assertLessEqual(len(job.split()), 63)
                    self.assertTrue(job.endswith(" &"))
        job = API["REAR_SWITCH_JOB"]
        review = API["REAR_REVIEW_JOB"]
        self.assertEqual(review, job[:-2] + " wait 10 tap 0.139 0.935 &")
        self.assertTrue(API["evidence"]("$ " + review + "\n")["job_started"])
        self.assertTrue(job.startswith(API["DIRECT_OPEN"] + " "))
        self.assertEqual(API["DIRECT_OPEN"].count(API["HOME"]), 2)
        # Shutter at 1x, choose 0.5x and shoot, return to 1x and shoot.
        taps = [tap.split()[:2] for tap in job.split(" tap ")[1:]]
        shutter = ["0.50", "0.828"]
        self.assertEqual(taps.count(shutter), 3)
        self.assertEqual(taps[-5::2], [shutter] * 3)
        left, right = taps[-4], taps[-2]
        self.assertLess(float(left[0]), 0.5)
        self.assertGreater(float(right[0]), 0.5)
        self.assertEqual(left[1], right[1])
        self.assertTrue(API["evidence"]("$ " + job + "\n")["job_started"])
        rejected = "$ /hakios/bin/rwtouch ...: more than 63 words: not run\n"
        self.assertFalse(API["evidence"](rejected)["job_started"])

    def test_rear_photo_prompt_order_and_delays(self):
        for name in ("REAR_PHOTO_JOB", "REAR_SWITCH_JOB"):
            job = API[name]
            taps = job.removeprefix(API["DIRECT_OPEN"]).split(" tap ")[1:]
            self.assertEqual([tap.split()[:2] for tap in taps[:3]],
                             [["0.68", "0.558"], ["0.50", "0.536"], ["0.50", "0.828"]])
            self.assertTrue(API["evidence"]("$ " + API["PREVIOUS_" + name] + "\n")["job_started"])
            if name == "REAR_SWITCH_JOB":
                for shutter, lens in ((2, 3), (4, 5)):
                    self.assertGreaterEqual(int(taps[shutter].split(" wait ")[1]), 15)
                    self.assertGreaterEqual(int(taps[lens].split(" wait ")[1]), 10)

    def test_delivery(self):
        data = API["evidence"](SESSION)
        session, = data["sessions"]
        self.assertTrue(data["physical_daemon_read"])
        self.assertEqual(session["cameracaptured_full_min"], 60)
        self.assertEqual(session["end"]["full"], 61)
        self.assertEqual(session["end"]["partial"], 1)
        self.assertEqual(data["kernel_stops"][0]["last_seq"], 86)
        self.assertEqual(data["graph_stops"][0]["primary_delivered"], 47)
        self.assertTrue(session["closed_idle"])
        self.assertTrue(data["loader_stops"][0]["drained"])
        interleaved = SESSION.replace("camera: session 2 start", "userspace output camera: session 2 start")
        self.assertTrue(API["evidence"](interleaved)["physical_daemon_read"])

    def test_client_and_source_must_match(self):
        for old, new in (("source=sensor", "source=pattern"), ("client=cameracaptured", "client=other"),
                         ("2 client", "3 client"), ("6301120", "6285600"), ("settle=19", "settle=81")):
            with self.subTest(change=new):
                self.assertFalse(API["evidence"](SESSION.replace(old, new))["physical_daemon_read"])
        launch = "exec: Camera gets DYLD_INSERT_LIBRARIES=/hakios/lib/libhakios-camapp.dylib\n"
        data = API["evidence"](launch)
        self.assertTrue(data["camera_exec"])
        self.assertFalse(data["physical_daemon_read"])
        self.assertFalse(data["graph_started"])

    def test_incomplete_or_faulted_session(self):
        for log in (SESSION.replace("idle=1", "idle=0"), SESSION.replace("closed", "a fault"),
                    SESSION.split("camera: session 2 ended")[0]):
            self.assertFalse(API["sessions"](log)[0]["closed_idle"])

    @unittest.skipUnless((KIT / "root.apfs").is_file(), "Local capture kit unavailable")
    def test_root_only_changes_rc(self):
        image = runpy.run_path(str(HERE.parent / "prepare-clock-root.py"))
        entries = image["read_root"](KIT / "root.apfs")
        before = entries.copy()
        report = API["apply"](entries)
        self.assertEqual([k for k in entries if entries[k] != before[k]], ["/etc/rc"])
        self.assertEqual(sha256(entries["/etc/rc"].data).hexdigest(), report["rc_sha256"])
        self.assertEqual(entries["/etc/rc"].data.count(b"/hakios/bin/rwtouch "), 1)
        with self.assertRaises(ValueError):
            API["apply"](entries)


if __name__ == "__main__":
    unittest.main()
