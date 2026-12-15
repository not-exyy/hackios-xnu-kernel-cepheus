#!/usr/bin/env python3
"""Package the reviewed static diagnostic PID1 as a reproducible RAM-only archive."""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import struct


def entry(name, data, mode, inode):
    name = name.encode("ascii") + b"\0"
    values = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0)
    header = b"070701" + b"".join(f"{v:08x}".encode() for v in values) + name
    return header + b"\0" * (-len(header) % 4) + data + b"\0" * (-len(data) % 4)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("init", type=Path)
    p.add_argument("out", type=Path, help="new output directory")
    p.add_argument("--init-sha256", required=True, help="SHA-256 recorded by the independent review")
    args = p.parse_args()
    data = args.init.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest != args.init_sha256:
        p.error("PID1 does not match the reviewed SHA-256")
    if len(data) < 64 or data[:7] != b"\x7fELF\x02\x01\x01":
        p.error("PID1 must be little-endian ELF64")
    if struct.unpack_from("<HH", data, 16) != (2, 183):
        p.error("PID1 must be an AArch64 executable")
    offset = struct.unpack_from("<Q", data, 32)[0]
    size, count = struct.unpack_from("<HH", data, 54)
    if size != 56 or not count or offset + size * count > len(data):
        p.error("invalid ELF program headers")
    for i in range(count):
        kind, flags = struct.unpack_from("<II", data, offset + i * size)
        if kind in (2, 3) or flags & 3 == 3:
            p.error("PID1 must be static, with no writable executable segment")
    archive = entry("init", data, 0o100755, 1) + entry("TRAILER!!!", b"", 0, 2)
    archive += b"\0" * (-len(archive) % 512)
    args.out.mkdir(parents=True, exist_ok=False)
    (args.out / "initramfs.cpio").write_bytes(archive)
    (args.out / "initramfs.cpio.gz").write_bytes(gzip.compress(archive, mtime=0))
    manifest = {"init_sha256": digest, "entries": [{"name": "init", "mode": "100755", "bytes": len(data)}],
                "files": {f.name: {"bytes": f.stat().st_size, "sha256": hashlib.sha256(f.read_bytes()).hexdigest()}
                          for f in args.out.iterdir()}}
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(args.out / "manifest.json")


if __name__ == "__main__":
    main()
