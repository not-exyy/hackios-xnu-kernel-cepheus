#!/usr/bin/env python3
"""Verify the cepheus rear tables against the local Semco modules and RAW10 registers."""
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("rear-modes.py")
api = runpy.run_path(str(SCRIPT))
FW = api["FW"]
camera_table = api["camera_table"]


def decode(data):
    header = struct.unpack_from("<8s8I", data)
    modes = list(struct.iter_unpack("<12I", data[40:40 + 48 * header[-1]]))
    cursor = 40 + 48 * len(modes)
    blocks = {}
    for i in range(2 + len(modes) + 6):
        if i == 2:
            count, = struct.unpack_from("<I", data, cursor)
            if count != len(modes) + 6:
                raise ValueError("Unexpected table count")
            cursor += 4
        name, length = struct.unpack_from("<8sI", data, cursor)
        cursor += 12
        end = cursor + length * 12
        blocks[name.rstrip(b"\0").decode()] = list(struct.iter_unpack("<HHBBBBI", data[cursor:end]))
        cursor = end
    if cursor != len(data):
        raise ValueError("Truncated or oversized RWCTAB02")
    return header, modes, blocks


class RearModes(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)

    def check_sensor(self, sensor, chip, mask, lanes, mode, margin, supply, reset_us, stock_mode=1):
        suffix = "-video" if stock_mode == 2 else ""
        name = f"camera-imx{chip:x}{suffix}.tab"
        module = FW / f"com.qti.sensormodule.semco_imx{chip:x}.bin"
        subprocess.run([sys.executable, SCRIPT, "--sensor", sensor, "--out", self.work],
                       check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(list(self.work.iterdir()), [self.work / name])
        table = camera_table(sensor, self.work)
        if stock_mode == 1 or (FW / name).exists():
            self.assertEqual(table, camera_table(sensor))
        header, modes, blocks = decode(table)
        self.assertEqual(header, (b"RWCTAB02", 0x34, 2, 2, 0x16, chip, mask, lanes, 1))
        self.assertEqual(modes, [mode])

        # Compare ordered writes, including duplicate registers. CFA is only
        # reported by the vendor reader and is absent from the packed header.
        original = self.work / "all.tab"
        listing = subprocess.check_output([sys.executable, api["CONVERTER"], module, original], text=True)
        self.assertRegex(listing, rf"(?m)^  mode {stock_mode}: .* fps, RGGB$")
        full_header, full_modes, full = decode(original.read_bytes())
        self.assertEqual(header[:-1], full_header[:-1])
        self.assertEqual(mode, full_modes[stock_mode])
        shared = ("pwrup", "pwrdn", "on", "off", "holdon", "holdoff", "init", "tpgoff")
        self.assertEqual(blocks, {"res0": full[f"res{stock_mode}"], **{key: full[key] for key in shared}})

        def power(kind, value, delay=0):
            return (kind, value, 0, 0, 0, 0, delay)

        self.assertEqual(blocks["pwrup"], [power(1, supply), power(2, supply), power(3, supply),
                                           power(0, 19200), power(8, 1, reset_us)])
        self.assertEqual(blocks["pwrdn"], [power(8, 0, reset_us), power(0, 0),
                                           power(3, 0), power(2, 0), power(1, 0)])
        for key in ("init", "res0"):
            self.assertTrue(all(v < 256 and (ab, db, op, pad, delay) == (2, 1, 0, 0, 0)
                                for _, v, ab, db, op, pad, delay in blocks[key]))
        for key, reg, value in (("on", 0x100, 1), ("off", 0x100, 0),
                                ("holdon", 0x104, 1), ("holdoff", 0x104, 0)):
            self.assertEqual(blocks[key], [(reg, value, 2, 1, 0, 0, 0)])

        registers = {reg: value for reg, value, *_ in blocks["res0"]}

        def word(address):
            return registers[address] << 8 | registers[address + 1]

        self.assertEqual(word(0x0112), 0x0a0a)
        self.assertEqual(registers[0x0114], mode[4] - 1)
        self.assertEqual((word(0x034c), word(0x034e)), mode[:2])
        self.assertEqual((word(0x0342), word(0x0340)), mode[8:10])
        self.assertEqual(word(0x0340) - word(0x0202), margin)
        if stock_mode == 2:
            self.assertEqual((word(0x0344), word(0x0348)), (0, 7999))
            self.assertEqual((word(0x0346), word(0x034a)), (744, 5255))
            self.assertEqual((registers[0x0900], registers[0x0901]), (1, 0x22))
            self.assertEqual((word(0x0408), word(0x040c)), (0, 4000))
            self.assertEqual(len(blocks["res0"]), 105)
            self.assertEqual(((mode[0] * 10 // 8 + 15) & ~15) * mode[1], 11268000)
        # V1.3.1 sensorDriverData also specifies this margin in lines.
        raw = module.read_bytes()
        entries, = struct.unpack_from("<I", raw, 0x98)
        pool, = struct.unpack_from("<Q", raw, entries + 24 + 8)
        self.assertEqual(struct.unpack_from("<Q", raw, pool + 46 * 8), (margin,))

        (self.work / name).write_bytes(table[:-1] + bytes([table[-1] ^ 1]))
        with self.assertRaises(ValueError):
            camera_table(sensor, self.work)

    def test_main(self):
        self.check_sensor("main", 0x586, 0xffffffff, 0x210,
                          (4000, 3000, 0, 0, 3, 1, 14, 478900000, 7872, 3072, 30000, 0x2b),
                          margin=48, supply=0, reset_us=2000)

    def test_main_video(self):
        self.check_sensor("main-video", 0x586, 0xffffffff, 0x210,
                          (4000, 2250, 0, 375, 3, 1, 14, 357120000, 7872, 2324, 30010, 0x2b),
                          margin=48, supply=0, reset_us=2000, stock_mode=2)

    def test_separate_video_output(self):
        photo = self.work / "camera-imx586.tab"
        photo.write_bytes(b"keep existing table")
        api["prepare"](["main-video"], out=self.work)
        self.assertEqual(photo.read_bytes(), b"keep existing table")
        video = self.work / "camera-imx586-video.tab"
        self.assertEqual(len(video.read_bytes()), 8024)
        video.write_bytes(b"keep existing video")
        subprocess.run([sys.executable, SCRIPT, "--out", self.work],
                       check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(video.read_bytes(), b"keep existing video")
        for sensor in ("main", "ultrawide"):
            self.assertEqual(camera_table(sensor, self.work), camera_table(sensor))

    def test_ultrawide(self):
        self.check_sensor("ultrawide", 0x481, 0xffff, 0x3210,
                          (4656, 2608, 0, 444, 4, 0, 14, 391680000, 5120, 2666, 30010, 0x2b),
                          margin=18, supply=1, reset_us=1000)

    def test_unexpected_module_keeps_previous_tables(self):
        self.assertEqual(set(api["SENSORS"]), {"main", "ultrawide"})
        main = "com.qti.sensormodule.semco_imx586.bin"
        (self.work / main).write_bytes((FW / main).read_bytes())
        (self.work / "com.qti.sensormodule.semco_imx481.bin").write_bytes((FW / main).read_bytes())
        previous = self.work / "camera-imx586.tab"
        previous.write_bytes(b"previous")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            api["prepare"](["main", "ultrawide"], self.work, self.work)
        self.assertEqual(previous.read_bytes(), b"previous")
        self.assertFalse((self.work / "camera-imx481.tab").exists())


if __name__ == "__main__":
    unittest.main()
