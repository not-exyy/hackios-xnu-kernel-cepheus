#!/usr/bin/env python3
"""Check reconstructed Mi 9 driver sources offline, without a device or a boot kit."""

import argparse
import hashlib
import os
import runpy
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
REAR = {
    "adreno.c": "3acde0a53dd4516b698927ca12061222fb15305ed22c3ffd5b30edbc7c1e73f7",
    "camera.c": "ad93f9b44ba04e1bf598a49c1e9b15093db9dfad51865df15c0daa74be48119e",
    "mic.c": "ddeef8af458d684a8cf66e22c251445f814d050b25e4c70a5e8fff601595d6eb",
    "sound.c": "fb817e7466ffeda93a687f1f59f230a1fc0c82305de4e369bd79eb1c8c5f683b",
    "thermal.c": "c9df3de3f0f968dd45095784ed48abbcaaa240d5201df1a04a5d1fc501aa81bd",
    "ufs.c": "e91564282725df11379b5db42d1a6cd6cd8423233121d2a7dfef7f2876c0c7b0",
}
# The UFS source embeds the synthetic storage fixture, never a physical GPT.
GALLERY = {
    "camera.c": "f0453eb0b586dd7dbaa643d0571c549e4cc5bb5812c21f8994f20d05e75ada39",
    "ufs.c": "bb12b2ab918a77b66ee7f2e7d98e40dddc6df90b5b27b71390580ca6f6ad2b67",
}


def compare(board, expected):
    for name, digest in expected.items():
        actual = hashlib.sha256((board / name).read_bytes()).hexdigest()
        if actual != digest:
            raise ValueError(f"{name} differs from the hardware reference ({actual})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path, help="local Darwin 1aa639d source tarball")
    parser.add_argument("--firmware", type=Path, help="also stage and test Adreno with local Mi 9 firmware")
    args = parser.parse_args()
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", CEPHEUS_VENUS_PROBE="1", CEPHEUS_CAMERA_MIC="1")

    def run(*cmd):
        subprocess.run(cmd, check=True, env=env)

    with tempfile.TemporaryDirectory(prefix="mi9-source-test-") as directory:
        work = Path(directory)
        tree = work / "darwin"
        board = tree / "drivers/board"
        run(sys.executable, HERE / "prepare-darwin.py", "--rear", "--archive", args.archive,
            "--destination", tree)
        public_board = (tree / "arch/arm64/boot/dts/cepheus/board.dts").read_text()
        if "storage {" in public_board or '"ufs_write=0"' not in public_board or '"ufs=0"' not in public_board:
            raise ValueError("Expected the default board to have UFS disabled")
        compare(board, REAR)
        profile = runpy.run_path(str(HERE.parent / "test-ufs-var.py"))["synthetic_profile"]
        with profile() as fixture:
            subprocess.run([sys.executable, HERE / "venus-gallery.py", board / "ufs.c", board / "camera.c"],
                           check=True, env=dict(env, CEPHEUS_UFS_PROFILE=str(fixture)))
        compare(board, GALLERY)
        print("Driver references and gallery with synthetic GPT passed.", flush=True)
        if args.firmware:
            gpu = HERE / "gpu"
            target = work / "a640-native"
            run(sys.executable, gpu / "prepare-native.py", "--firmware", args.firmware, target)
            if len(list(target.iterdir())) != 24:
                raise ValueError("Expected 24 generated native files")
            for name in ("test-native", "test-dcvs"):
                binary = work / name
                run("cc", "-std=c11", "-O2", "-Wall", "-Werror", "-I", target,
                    gpu / (name + ".c"), "-o", binary)
                run(binary)


if __name__ == "__main__":
    main()
