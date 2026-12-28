#!/usr/bin/env python3
"""Verify a local control MOV on macOS without writing any video or frames."""
import argparse
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MOV = HERE.parents[2] / "build/cepheus-nabu/mi9-camera-main-avc-parallel-20261227/camera-recording.mov"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("movie", type=Path, nargs="?", default=MOV)
    parser.add_argument("--sanitize", action="store_true", help="Enable AddressSanitizer and UBSan")
    args = parser.parse_args()
    if not args.movie.is_file():
        parser.error(f"Missing control MOV {args.movie}")
    flags = ["-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else ["-O2"]
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "check"
        subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations", *flags,
                        "-fobjc-arc", "-framework", "AVFoundation", "-framework", "CoreMedia",
                        "-framework", "CoreFoundation", "-framework", "Foundation",
                        HERE / "venus-avcc.c", HERE / "test-venus-avcc.m", "-o", binary], check=True)
        subprocess.run([binary, args.movie.resolve()], check=True)


if __name__ == "__main__":
    main()
