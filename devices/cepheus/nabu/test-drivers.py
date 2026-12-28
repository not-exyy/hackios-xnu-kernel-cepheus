#!/usr/bin/env python3
"""Run Bluetooth, RTC, TLMM and local GPIO tests on macOS, with no phone.

Usage: python3 devices/cepheus/nabu/test-drivers.py [--gpio-only] [patched-common-tree] [patched-darwin-tree]
Uses the repository root by default. Requires the Xcode command line tools.
--gpio-only runs the Mi 9 button, touch and amplifier mapping checks plus the
buttons model and, if present, the FTM5 model's twelve GPIO probe scenarios.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


SUITES = ("cepheus_bt_test", "bt_uart_test", "bt_host_test", "rtc_driver_test", "tlmm_test")


def prepare(tree, tmp):
    workbench = tree / "workbench"
    configs = tree / "arch/arm64/configs/kconfig"
    profile = "darwin" if (configs / "darwin.config").is_file() else "hakios"
    subprocess.run([sys.executable, "-B", "tools/gen_headers.py", "--devices",
                    workbench / "devices", "--out", tmp, profile], cwd=tree, check=True)

    # Recreate the two XNU include paths used by these drivers, outside the source tree.
    (tmp / "board").symlink_to(tree / "drivers/board")
    (tmp / "sys").mkdir()
    (tmp / "sys/board").symlink_to(tree / "include/board")
    (tmp / "sys/sysmacros.h").write_text("#include <sys/types.h>\n")

    # The Linux workbench supplies some definitions that the macOS SDK already has.
    fake = tmp / "fake"
    shutil.copytree(workbench / "fakekernel", fake)
    for name in ("errno.h", "ioccom.h", "ttycom.h"):
        (fake / "sys" / name).unlink()
    header = fake / "fakekernel.h"
    header.write_text(header.read_text().replace("typedef long user_ssize_t;", ""))

    # macOS condition variables use CLOCK_REALTIME for absolute timed waits.
    source = fake / "fakekernel.c"
    code = source.read_text().replace("pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);", "")
    source.write_text(code.replace("clock_gettime(CLOCK_MONOTONIC,", "clock_gettime(CLOCK_REALTIME,"))
    return fake, profile


def check(tree, tmp, gpio_only):
    print(f"Testing {tree}", flush=True)
    fake, profile = prepare(tree, tmp)
    workbench = tree / "workbench"
    cc = ["xcrun", "--sdk", "macosx", "clang", "-std=gnu11", "-O1", "-pthread",
          "-Wall", "-Wextra", "-Wno-unknown-pragmas", "-Wno-unused-parameter",
          "-Wno-missing-field-initializers", "-Wno-macro-redefined", "-include", "sys/termios.h",
          "-I", workbench, "-I", fake, "-I", tmp, "-I", tree / "arch/arm64/boot"]
    obj = tmp / "fakekernel.o"
    subprocess.run(cc + ["-c", fake / "fakekernel.c", "-o", obj], cwd=tmp, check=True)
    total = 0
    # A local mapping must never receive the whole-controller tile offset again.
    for target in ("BUTTON", "TOUCH", "AMP"):
        exe = tmp / target
        subprocess.run(cc + ["-D" + target, "-DTEST_RD=" + profile + "_test_rd",
                            "-DTEST_WR=" + profile + "_test_wr", "-DBOARD=" + profile + "_board",
                            "-Wl,-dead_strip", obj, Path(__file__).resolve().with_name("test-gpio.c"),
                            "-o", exe], cwd=tmp, check=True)
        subprocess.run([exe], cwd=tmp, check=True)
        print(f"  {target} local GPIO mapping passed", flush=True)
        total += 1
    suites = ["buttons_driver_test"]
    if (workbench / "touch_ftm5_cepheus_test.c").exists():
        suites.append("touch_ftm5_cepheus_test")
    if not gpio_only:
        suites.extend(SUITES)
    for suite in suites:
        exe = tmp / suite
        subprocess.run(cc + [obj, workbench / (suite + ".c"), "-o", exe], cwd=tmp, check=True)
        scenarios = subprocess.check_output([exe], cwd=tmp, text=True, timeout=15).split()
        touch = suite == "touch_ftm5_cepheus_test"
        if touch:
            # Exercise the probe's GPIO paths. This model reports failures by assert().
            wanted = "identity mismatch nack stretch timeout rail reset busy alternate egpio unmap board".split()
            if not set(wanted).issubset(scenarios):
                raise SystemExit("Missing FTM5 probe scenarios")
            scenarios = wanted
        if not scenarios or len(set(scenarios)) != len(scenarios):
            raise SystemExit(f"{suite} returned an empty or duplicate scenario list")
        for case in scenarios:
            result = subprocess.run([exe, case], cwd=tmp, text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, timeout=30)
            if result.returncode or (not touch and [case, "ok"] not in [s.split() for s in result.stdout.splitlines()]):
                raise SystemExit(f"FAILED {suite} {case} (exit {result.returncode})\n{result.stdout}")
        print(f"  {suite}  {len(scenarios)} passed", flush=True)
        total += len(scenarios)
    return total


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trees", nargs="*", type=Path,
                        default=[Path(__file__).resolve().parents[3]])
    parser.add_argument("--gpio-only", action="store_true", help="Run the local GPIO users only")
    args = parser.parse_args()
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    total = 0
    for tree in args.trees:
        with tempfile.TemporaryDirectory(prefix="cepheus-tests-") as folder:
            total += check(tree.resolve(), Path(folder), args.gpio_only)
    print(f"OK  {total} host scenarios")


if __name__ == "__main__":
    main()
