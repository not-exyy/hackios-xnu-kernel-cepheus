#!/usr/bin/env python3
"""Verify the split SM8150 Venus image from stock Mi 9 V12.5.1.0.RFAMIXM."""
from hashlib import sha256
from pathlib import Path
import argparse
import struct

HERE = Path(__file__).resolve().parent
DIRECTORY = HERE.parents[2] / 'firmware/ios27-24B156/venus-cepheus'
NON_HLOS = "ad3065908314ca6693953494a6f2f270bad7efa05e20ddaaa8dc7f61eafb6a35"
HASHES = {
    "venus.mdt": "32fa480df84f3f3f887110a862fd4c4f14236bfea2d3581a637e123f27219c91",
    "venus.b00": "3f9d96068e1120aa04092f53c26ced7166a41afa33601a82d9bd55dba648e8dd",
    "venus.b01": "60c15bc130ee2bc58ac57531c9d195e41a6c8d1dac149488bd0da7dd5986aa7b",
    "venus.b02": "5aea9d7314894b19ae6b5caa9e7e71e2414311d1ff42185285fb126777bc37f6",
    "venus.b03": "39ae162273b0214c2960363d2d21f115fbe2075020a61aaf3b86b01c374ecf56",
    "venus.b04": "43b09596e1496809aaa964b34c146580f0566c86bc9d7218a1288fd15fb93424",
}


def validate(files):
    for name, digest in HASHES.items():
        if name not in files or sha256(files[name]).hexdigest() != digest:
            raise ValueError(f"Unexpected Mi 9 Venus file {name}")
    header = files["venus.mdt"]
    if header != files["venus.b00"] + files["venus.b01"]:
        raise ValueError("Inconsistent metadata")
    last = 0
    for i in range(2, 5):
        kind, _, _, pa, size, mem, flags, _ = struct.unpack_from("<8I", header, 52 + i * 32)
        off = pa - 0x0f500000
        if not (kind == 1 and flags & (1 << 27) and off >= last and 0 < size <= mem
                and off + mem <= 0x500000 and size == len(files[f"venus.b{i:02d}"])):
            raise ValueError(f"Invalid Venus segment {i}")
        last = off + mem
    return files


def load(directory=DIRECTORY):
    return validate({name: (directory / name).read_bytes() for name in HASHES})


def extract(path, directory):
    # Optional import only. Never mount or modify the firmware volume.
    from pyfatfs.PyFatFS import PyFatFS
    if path.stat().st_size != 200634368 or sha256(path.read_bytes()).hexdigest() != NON_HLOS:
        raise ValueError("Expected NON-HLOS.bin from Xiaomi cepheus V12.5.1.0.RFAMIXM")
    with PyFatFS(str(path), read_only=True) as fat:
        files = validate({name: fat.readbytes("/IMAGE/" + name.upper()) for name in HASHES})
    directory.mkdir(exist_ok=True, parents=True)
    for name, data in files.items():
        target = directory / name
        if not target.exists():
            with target.open("xb") as out:
                out.write(data)
    load(directory)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--extract", type=Path, help="stock NON-HLOS.bin (requires pyfatfs)")
    parser.add_argument("--directory", type=Path, default=DIRECTORY)
    args = parser.parse_args()
    if args.extract:
        extract(args.extract, args.directory)
    print("Validated", len(load(args.directory)), "Mi 9 Venus files")
