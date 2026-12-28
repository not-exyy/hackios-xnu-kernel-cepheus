#!/usr/bin/env python3
"""Offline RX2 sensor-frame regression tests, with no Fastboot calls."""
from pathlib import Path
import runpy
import struct
import tempfile
from unittest.mock import patch
import unittest

HERE = Path(__file__).resolve().parent
API = runpy.run_path(str(HERE / "run-camera.py"))
FRAME = API["driver_frame"]


class Recordings(unittest.TestCase):
    def test_writer_snapshot_survives_export(self):
        poll = API["poll_movie"]
        first = b"hakios: cameracaptured: movie sink video=60\nhakios: Camera: movie finished error=0\n"
        movie = type("Sink", (), {"count": 0, "read": lambda self, data: None})()
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            status = set()
            for data in [b"hakios: Camera: movie started\n", first, first[12:] + b"export"]:
                with patch.dict(poll.__globals__, movie_snapshot=lambda *args: data):
                    poll(movie, folder / "movie-console.raw", status, folder)
            self.assertEqual((folder / "movie-final.raw").read_bytes(), first)

    def check_frame(self, sensor, chip, w, h, stride):
        size = h * stride
        data = bytearray(((4096 + 2 * size + 16383) // 16384) * 16384)
        struct.pack_into("<8s8I16sI", data, 0, b"RWCAM001", w, h, stride, 1, 0, 1, size, 1, chip, 0)
        data[4096:4106] = bytes(range(10))
        wire = w * h * 5 // 4
        log = ("camera: frame 1 written, 58 ms after the sensor was started\n"
               "camera: the frame's first bytes: 00 01 02 03 04 05 06 07 08 09 ... (frames done: 1)\n"
               f"camera: after the frames: CSID rx irq 1, packets {h}, ecc 0, crc 0; "
               f"RDI0 irq 3 status 0, bytes {wire}/0; IFE irq 1 0, violation 0; bus irq 2 0 0, comp error 0;\n")
        report = FRAME(data, log, sensor)
        self.assertEqual(report["wire_bytes"], wire)
        self.assertEqual(report["pixels"]["bytes"], size)
        self.assertEqual(report["bayer"], "RGGB")
        other = "ultrawide" if sensor == "main" else "main"
        for wrong in ("front", other):
            with self.assertRaises(ValueError):
                FRAME(data, log, wrong)
        for part in ("crc 0", "ecc 0", "violation 0", "comp error 0", f"bytes {wire}", f"packets {h}"):
            with self.assertRaises(ValueError):
                FRAME(data, log.replace(part, part.split(" ")[0] + " 1"), sensor)
        for offset in (24, 36, 40, 4096):
            data[offset] ^= 1
            with self.assertRaises(ValueError):
                FRAME(data, log, sensor)
            data[offset] ^= 1
        data.pop()
        with self.assertRaises(ValueError):
            FRAME(data, log, sensor)

    def test_main(self):
        self.check_frame("main", b"IMX586", 4000, 3000, 5008)

    def test_ultrawide(self):
        self.check_frame("ultrawide", b"IMX481", 4656, 2608, 5824)


if __name__ == "__main__":
    unittest.main()
