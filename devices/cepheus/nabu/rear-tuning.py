#!/usr/bin/env python3
"""Build RWCISP02 files from the Mi 9 Semco V12.5.1.0.RFAMIXM colour profiles.

Use com.qti.tuned.semco_imx{586,481}.bin from /vendor/lib64/camera.
This is the Parameter Parser V1.3.1 counterpart of camtuning.py. Select
the base IPE colour correction, IFE lens shading and AWB references
without flash, for the two specific sensor modes in rear-modes.py.
Keep both inputs and results local.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import tempfile
from typing import NamedTuple

FW = Path(__file__).resolve().parents[3] / "fw-camera"
W, H = 17, 13
GRID = W * H
# Same lookup temperatures as components/camera/tools/camtuning.py.
CCTS = (10000, 7500, 6500, 5000, 4150, 4000, 3800, 2850, 2300, 1900)


class Sensor(NamedTuple):
    chip: str
    source: str
    result: str


SENSORS = {
    "main": Sensor("imx586",
                   "54bef5b716f8bde33d0fb181860cf0b5a40b95ee0f72bc401faf9d22f5737faf",
                   "458ae601fb3c50b07a446faad651807616086988de4d3a2fcbf2c2e5ed0213cf"),
    "ultrawide": Sensor("imx481",
                        "441840f99115ca0143fa6a143b4eb084c5e96fe1cfb3302814abbb60c167e39e",
                        "ae321f56137f2524d8f5c7175eb62b7f7e67bcb1cfd22ac523b4fa905e1c5b56"),
}


def tuning_name(sensor):
    return f"camera-{SENSORS[sensor].chip}.isp"


def checked(path, expected):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"{path}: unexpected SHA-256 for cepheus V12.5.1.0.RFAMIXM")
    return data


def camera_tuning(sensor, directory=FW):
    """Return only the reviewed, mode-specific RWCISP02 for this sensor."""
    return checked(Path(directory) / tuning_name(sensor), SENSORS[sensor].result)


class Chromatix:
    """V1.3.1 uses 64-bit symbol and scalar slots, with packed float arrays."""

    def __init__(self, data):
        if not data.startswith(b"QTI Chromatix Header") or b"Parameter Parser V1.3.1" not in data[:96]:
            raise ValueError("Unexpected QTI tuning header")
        offset, count = struct.unpack_from("<II", data, 0x98)
        table, start, size, pool, base, length = struct.unpack_from("<6Q", data, offset)
        if (count, table, pool) != (3, 0, 1) or size % 72 or start + size != base or base + length > len(data):
            raise ValueError("Unexpected V1.3.1 symbol table")
        self.symbols = {}
        for sid, name, _, parent, pos, n in struct.iter_unpack("<Q32s4Q", data[start:base]):
            if sid in self.symbols or pos + n > length:
                raise ValueError(f"Invalid Chromatix symbol {sid}")
            self.symbols[sid] = (name.rstrip(b"\0").decode("ascii"), parent,
                                 memoryview(data)[base + pos:base + pos + n])

    def get(self, sid, expected, parent=0xffffffff):
        name, mode, raw = self.symbols[sid]
        if (name, mode) != (expected, parent):
            raise ValueError(f"Expected {expected} in mode {parent}, got {name} in mode {mode}")
        return raw

    def lighting(self, shading):
        # The first cc13 in both files is BPS with an identity matrix.
        # Resolve the mode's named roots instead of taking the first tree.
        if shading:
            name = "lsc34"
            root = self.get(31, "lsc34_ife", 2)
            steps = ("lens_position", "drc_gain", "hdr_aec")
            count, sid = struct.unpack_from("<2Q", root, -32)
        else:
            name = "cc13"
            root = self.get(47, "cc13_ipe", 3)
            steps = ("drc_gain", "hdr_aec")
            count, sid = struct.unpack_from("<2Q", root, -16)

        def read(kind):
            return self.get(sid, f"mod_{name}_{kind}_data")

        for step in steps:
            if count != 1:
                raise ValueError(f"Ambiguous {name} {step}")
            count, sid = struct.unpack_from("<2Q", read(step), -16)
        led = read("led_idx")
        if len(led) != count * 24:
            raise ValueError(f"Unexpected {name} LED count")
        (lights, sid), = [(n, ref) for index, n, ref in struct.iter_unpack("<3Q", led) if index == 0]
        aec = read("aec")
        if not 1 <= lights <= 6 or len(aec) != lights * 48:
            raise ValueError(f"Unexpected {name} AEC count")
        last = 0
        for low, high, n, sid in struct.iter_unpack("<f4xf20x2Q", aec):
            cct = read("cct")
            size = 3568 if shading else 72
            if not (last < low <= high <= 1000 and 1 <= n <= 6 and len(cct) == n * size):
                raise ValueError(f"Invalid {name} light range")
            last = high
            yield low, high, [cct[i:i + size] for i in range(0, len(cct), size)]


def crop(grid):
    """Project the IMX481 full-field grid onto the res1 RAW Bayer cells."""
    # The ISP interpolates between the first and last 2x2 cell. Res1 covers
    # y=444..3051 of the full 3496 rows. Horizontal coverage is unchanged.
    top, rows, full = 444 // 2, 2608 // 2, 3496 // 2
    for y in range(H):
        row, rem = divmod(top * (H - 1) + y * (rows - 1), full - 1)
        for x in range(W):
            i = row * W + x
            yield grid[i] + (grid[i + W] - grid[i]) * rem / (full - 1)


def coefficients(raw, shading, sensor):
    if not shading:
        matrix = struct.unpack_from("<9f", raw, 16)
        if any(raw[52:]) or not all(-1 < x < 2.5 for x in matrix) or not all(
                1 < matrix[4 * i] < 2.5 and abs(sum(matrix[3 * i:3 * i + 3]) - 1) < 0.001 for i in range(3)):
            raise ValueError("Unexpected colour matrix or offsets")
        return matrix
    gains = []
    # Each 221-float plane has one alignment word at its end.
    for plane in range(4):
        grid = struct.unpack_from("<222f", raw, 16 + plane * 888)
        if grid[-1] != 0 or not 0.95 < grid[GRID // 2] < 1.05 or not all(0.9 < x < 6 for x in grid[:-1]):
            raise ValueError("Unexpected lens shading gain or padding")
        gains.extend(crop(grid) if sensor == "ultrawide" else grid[:-1])
    return gains


def convert(sensor, data):
    profile = Chromatix(data)
    out = bytearray(b"RWCISP02")
    for shading in (False, True):
        tree = list(profile.lighting(shading))
        out += struct.pack("<I", len(tree))
        for low, high, ranges in tree:
            out += struct.pack("<2fI", low, high, len(ranges))
            last = 0
            for raw in ranges:
                start, end = struct.unpack_from("<f4xf", raw)
                if not last < start <= end <= 10000:
                    raise ValueError("Unexpected colour temperature range")
                last = end
                values = coefficients(raw, shading, sensor)
                out += struct.pack(f"<2f{len(values)}f", start, end, *values)
    refs = profile.get(86, "refPtV1", 5)
    if len(refs) != 288 or any(refs[26 * 8:]):
        raise ValueError("Unexpected AWB reference count")
    out += struct.pack("<I", len(CCTS))
    for (red, blue), cct in zip(struct.iter_unpack("<f4xf4x", refs[48:26 * 8]), CCTS):
        if not (0.25 < red < 1.5 and 0.15 < blue < 1):
            raise ValueError("Unexpected AWB reference point")
        out += struct.pack("<3f", red, blue, cct)
    return bytes(out)


def prepare(sensors, module_dir=FW, out=FW):
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        for sensor in sensors:
            spec = SENSORS[sensor]
            path = module_dir / f"com.qti.tuned.semco_{spec.chip}.bin"
            data = convert(sensor, checked(path, spec.source))
            (work / tuning_name(sensor)).write_bytes(data)
            camera_tuning(sensor, work)
        for sensor in sensors:
            name = tuning_name(sensor)
            (work / name).replace(out / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module-dir", type=Path, default=FW)
    parser.add_argument("--out", type=Path, default=FW)
    parser.add_argument("--sensor", choices=SENSORS, help="default: both rear cameras")
    args = parser.parse_args()
    sensors = [args.sensor] if args.sensor else list(SENSORS)
    try:
        prepare(sensors, args.module_dir, args.out)
    except (OSError, ValueError, struct.error, KeyError) as error:
        parser.error(str(error))
    for sensor in sensors:
        table = camera_tuning(sensor, args.out)
        print(f"{args.out / tuning_name(sensor)}: {len(table)} bytes, SHA-256 {SENSORS[sensor].result}")


if __name__ == "__main__":
    main()
