#!/usr/bin/env python3
"""Check the patched Mi 9 microphone and run its host models under ASan + UBSan on macOS."""
import argparse
from pathlib import Path
import runpy
import subprocess
import tempfile

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tree", type=Path, help="Darwin tree after prepare-darwin.py")
    args = parser.parse_args()
    tree = args.tree.resolve()
    folder = Path(__file__).resolve().parent
    patch = folder / "mic-tavil-darwin.patch"
    with patch.open("rb") as f:
        subprocess.run(["patch", "--dry-run", "-s", "-f", "-R", "-F0", "-p1"], stdin=f, cwd=tree, check=True)
    prepare = runpy.run_path(str(folder / "test-drivers.py"))["prepare"]
    with tempfile.TemporaryDirectory(prefix="cepheus-mic-") as workdir:
        tmp = Path(workdir)
        fake, _ = prepare(tree, tmp)
        exe = tmp / "mic_driver_test"
        workbench = tree / "workbench"
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-std=gnu11", "-O1", "-pthread",
                        "-Wall", "-Wextra", "-Wno-unknown-pragmas", "-Wno-unused-parameter",
                        "-Wno-macro-redefined", "-include", "sys/termios.h", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I", workbench, "-I", fake, "-I", tmp,
                        "-I", tree / "arch/arm64/boot", fake / "fakekernel.c",
                        workbench / "mic_driver_test.c", "-o", exe], cwd=tmp, check=True)
        scenarios = subprocess.check_output([exe], cwd=tmp, text=True, timeout=15).split()
        required = {"tavil_power_test", "tavil_hal_test", "tavil_periods_test"}
        if not required.issubset(scenarios) or len(set(scenarios)) != len(scenarios):
            raise SystemExit("Missing or duplicate microphone tests")
        for scenario in scenarios:
            subprocess.run([exe, scenario], cwd=tmp, timeout=30, check=True)
        print(f"OK  {len(scenarios)} microphone driver scenarios")

if __name__ == "__main__":
    main()
