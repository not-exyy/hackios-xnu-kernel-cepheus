#!/usr/bin/env python3
"""Build the two default single-mode cepheus rear sensor tables in fw-camera/.

Use --sensor main-video to create just camera-imx586-video.tab, a separate
4000x2250 video table. The default photo tables keep their original names.

Use the Semco com.qti.sensormodule.*.bin files from /vendor/lib64/camera
on cepheus V12.5.1.0.RFAMIXM. Keep the modules and generated tables local.
Run prepare-darwin.py first to materialize the V1.3.1 camsensor.py reader.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from typing import NamedTuple

TOP = Path(__file__).resolve().parents[3]
FW = TOP / "fw-camera"
CONVERTER = TOP / "references/cepheus-darwin-nabu/components/camera/tools/camsensor.py"


class Sensor(NamedTuple):
    chip: str
    module_sha256: str
    table_sha256: str
    stock_mode: int = 1
    suffix: str = ""


SENSORS = {
    "main": Sensor("imx586",
                   "b9d22a7517c6df935b1fc881e16854f0a0282c7472750d3ec0ab5c60e23d0857",
                   "9b74d984564a29603c8e2a38af2363a1519ef40f53dafaa69e20887d04607a05"),
    "ultrawide": Sensor("imx481",
                        "1907c7956b1910a26c500fee14b3d06d30d438f30e41d69874a62062b509bd50",
                        "d2c15e50cc6646f41c57aa6008d757ccb2bbf4608fcf206e782212f611c9f32b"),
}
PROFILES = {
    **SENSORS,
    "main-video": Sensor("imx586", SENSORS["main"].module_sha256,
                         "b12ef303cb57968097fd461e42e5aaf520acee960d147294f316db3c1b26e54d",
                         stock_mode=2, suffix="-video"),
}
HEADER = struct.Struct("<8s8I")
MODE = struct.Struct("<12I")
BLOCK = struct.Struct("<8sI")
ENTRY = struct.Struct("<HHBBBBI")


def table_name(sensor):
    spec = PROFILES[sensor]
    return f"camera-{spec.chip}{spec.suffix}.tab"


def checked(path, expected):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"{path}: unexpected SHA-256 for cepheus V12.5.1.0.RFAMIXM")
    return data


def camera_table(sensor, directory=FW):
    """Return only the reviewed, single-mode RWCTAB02 for the RAM root."""
    return checked(Path(directory) / table_name(sensor), PROFILES[sensor].table_sha256)


def single_mode(data, stock_mode=1):
    """Keep one reviewed stock mode, preserving all writes and delays."""
    magic, *identity, count = HEADER.unpack_from(data)
    if magic != b"RWCTAB02" or count not in (4, 6):
        raise ValueError("Unexpected rear sensor table header")
    if stock_mode != 1 and not (stock_mode == 2 and count == 6 and identity[4] == 0x586):
        raise ValueError("Unsupported rear camera mode")
    mode = MODE.unpack_from(data, HEADER.size + stock_mode * MODE.size)
    offset = HEADER.size + count * MODE.size

    def block(expected):
        nonlocal offset
        name, length = BLOCK.unpack_from(data, offset)
        start = offset
        offset += BLOCK.size + length * ENTRY.size
        if name.rstrip(b"\0") != expected or not length or offset > len(data):
            raise ValueError(f"Invalid RWCTAB02 block {expected!r}")
        return data[start:offset]

    # IMX586 has zero supply values in pwrup. Preserve the vendor's exact
    # sequence, including those defaults. The direction comes from the block.
    power = block(b"pwrup") + block(b"pwrdn")
    tables, = struct.unpack_from("<I", data, offset)
    offset += 4
    if tables != count + 6:
        raise ValueError("Unexpected number of rear sensor register tables")
    resolutions = [block(f"res{i}".encode()) for i in range(count)]
    common = [block(name) for name in (b"on", b"off", b"holdon", b"holdoff", b"init", b"tpgoff")]
    if offset != len(data):
        raise ValueError("Trailing bytes after RWCTAB02 tables")
    res0 = b"res0".ljust(8, b"\0") + resolutions[stock_mode][8:]
    return (HEADER.pack(magic, *identity, 1) + MODE.pack(*mode) + power +
            struct.pack("<I", 1 + len(common)) + res0 + b"".join(common))


def prepare(sensors, module_dir=FW, out=FW):
    """Stage and verify every requested table before replacing any output."""
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        for sensor in sensors:
            spec = PROFILES[sensor]
            source = module_dir / f"com.qti.sensormodule.semco_{spec.chip}.bin"
            checked(source, spec.module_sha256)
            table = work / table_name(sensor)
            subprocess.run([sys.executable, CONVERTER, source, table], check=True,
                           stdout=subprocess.DEVNULL)
            table.write_bytes(single_mode(table.read_bytes(), spec.stock_mode))
            camera_table(sensor, work)
        for sensor in sensors:
            name = table_name(sensor)
            (work / name).replace(out / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module-dir", type=Path, default=FW)
    parser.add_argument("--out", type=Path, default=FW)
    parser.add_argument("--sensor", choices=PROFILES, help="default: main and ultrawide only")
    args = parser.parse_args()
    sensors = [args.sensor] if args.sensor else list(SENSORS)
    try:
        prepare(sensors, args.module_dir, args.out)
    except (OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    for sensor in sensors:
        table = camera_table(sensor, args.out)
        mode = MODE.unpack_from(table, HEADER.size)
        phy = "C-PHY" if mode[5] else "D-PHY"
        print(f"{args.out / table_name(sensor)}: stock res{PROFILES[sensor].stock_mode} -> res0, "
              f"{mode[0]}x{mode[1]} RAW10 {mode[10] / 1000:.2f} fps, {mode[4]} {phy}, {len(table)} bytes")


if __name__ == "__main__":
    main()
