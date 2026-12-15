#!/usr/bin/env python3
"""Restore the verified buttons-v2 RAM boot with the existing read-only UFS System."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

CEPHEUS = Path(__file__).resolve().parent.parent
KIT = CEPHEUS.parents[1] / "build/cepheus-24B156-ufs-buttons-v2"
MANIFEST_SHA256 = "619eba0368a56f961c0f3776bbc79512a9644c97fd02fe394d065147053d175f"
UFS_ROOT = "-- the Darwin root volume on /dev/ufs_darwin as the root --"


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def snapshot(out):
    target = out / "kit"
    target.mkdir()
    manifest = target / "manifest.json"
    shutil.copy2(KIT / manifest.name, manifest)
    if digest(manifest) != MANIFEST_SHA256:
        raise ValueError("Original buttons-v2 manifest SHA-256 differs")
    spec = json.loads(manifest.read_text())
    for name, row in spec["files"].items():
        p = target / name
        shutil.copy2(KIT / name, p)
        if p.stat().st_size != row["bytes"] or digest(p) != row["sha256"]:
            raise ValueError(f"Kit hash or size mismatch: {name}")
    proof = json.loads((target / "ufs-install-proof.json").read_text())
    if not (proof["readback_matches"] and proof["gpt_unchanged_after_write"] and
            proof["readback_sha256"] == spec["source_system_sha256"]):
        raise ValueError("UFS installation proof differs from buttons-v2 System")
    return target, proof


def fastboot(out, serial, *cmd, timeout=6):
    argv = ["fastboot", "-s", serial, *map(str, cmd)]
    proc = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
    reply = proc.stdout + proc.stderr
    with (out / "loader.log").open("a") as f:
        f.write(f"{' '.join(argv)}\n{reply}\n")
    if proc.returncode:
        raise RuntimeError(f"{' '.join(argv)}: {reply.strip()}")
    return reply


def getvar(out, serial, key):
    text = fastboot(out, serial, "getvar", key)
    values = re.findall(rf"(?m)^{re.escape(key)}:[ \t]*(\S[^\r\n]*)$", text)
    if len(values) != 1:
        raise ValueError(f"Unexpected getvar {key} reply: {text.strip()}")
    return values[0].strip()


def ready(out, kit, proof, return_current):
    lines = subprocess.check_output(["fastboot", "devices"], text=True, timeout=6).splitlines()
    devices = [line.split() for line in lines if line.strip()]
    if len(devices) != 1 or len(devices[0]) < 2 or devices[0][1] != "fastboot":
        raise ValueError("Expected exactly one Fastboot device")
    serial = devices[0][0]
    if serial != "xnuloader":
        if serial != proof["device_serial"] or getvar(out, serial, "product") != "cepheus":
            raise ValueError("Stock Fastboot identity differs from the UFS installation proof")
        fastboot(out, serial, "boot", kit / "cepheus-ufs-loader.img", timeout=30)
        deadline = time.monotonic() + 30
        while True:
            try:
                board = getvar(out, "xnuloader", "board")
                break
            except (subprocess.TimeoutExpired, RuntimeError):
                if time.monotonic() >= deadline:
                    raise TimeoutError("Temporary loader did not appear")
                time.sleep(0.5)
    else:
        board = getvar(out, serial, "board")
    if board != "cepheus" or getvar(out, "xnuloader", "usb").split()[0] != "rx2":
        raise ValueError("Expected cepheus loader using rx2")
    state = getvar(out, "xnuloader", "result").split()[0]
    if state in ("idle", "returned"):
        return
    if state != "running":
        raise ValueError(f"Unexpected initial loader state {state}")
    if not return_current:
        raise ValueError("XNU is running. --return-current allows ending the current RAM boot.")
    fastboot(out, "xnuloader", "oem", "stop")
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        state = getvar(out, "xnuloader", "result").split()[0]
        if state == "returned":
            return
        if state != "running":
            raise ValueError(f"Expected running -> returned after stop, observed {state}")
        time.sleep(0.5)
    raise TimeoutError("XNU did not reach returned after stop")


def check_capture(out, kit, proof):
    live = out / "live"
    line = (out / "bootargs.txt").read_text().strip()
    profile = (kit / "bootargs.txt").read_text().strip()
    if not re.fullmatch(r"loader_return_after=0 epoch=\d+ " + re.escape(profile), line):
        raise ValueError("Transmitted boot arguments differ from buttons-v2")
    log = (live / "kernel.log").read_text()
    observed = re.findall(r"(?m)^cmdline: ([^\r\n]+)$", log)
    prefix = r"debug=0x8 lowdma=0x[0-9a-fA-F]+ lowdma_mb=128 ufs_shared_pa=0x[0-9a-fA-F]+ "
    if len(observed) != 1 or not re.fullmatch(prefix + re.escape(line), observed[0]):
        raise ValueError("Captured kernel command line differs from transmitted boot arguments")
    if UFS_ROOT not in log or not re.search(r"(?m)^result: running\b", (live / "result.txt").read_text()):
        raise ValueError("Capture does not confirm running XNU with the Darwin UFS root")
    names = ("kernel.raw", "kernel.log", "screen.raw", "screen.png", "capture.json")
    artifacts = {}
    for name in names:
        p = live / name
        if not p.stat().st_size:
            raise ValueError(f"Empty capture: {name}")
        artifacts[name] = digest(p)
    return {"cmdline": observed[0], "ufs_root": "/dev/ufs_darwin",
            "installed_system_sha256": proof["readback_sha256"], "live_sha256": artifacts}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="new evidence directory")
    parser.add_argument("--return-current", action="store_true")
    parser.add_argument("--reload-loader", action="store_true",
                        help="return through stock Fastboot and RAM-boot the pinned loader image")
    parser.add_argument("--capture-after", type=int, default=125, metavar="SECONDS")
    args = parser.parse_args()
    if args.capture_after < 0:
        parser.error("--capture-after must be nonnegative")
    out = args.out.resolve()
    if out.exists():
        parser.error(f"Choose a new evidence directory: {out}")
    out.mkdir(parents=True)
    result = {"restored": False, "source_kit": str(KIT), "manifest_sha256": MANIFEST_SHA256,
              "capture_after_seconds": args.capture_after}
    try:
        kit, proof = snapshot(out)
        if args.reload_loader:
            reset = [sys.executable, CEPHEUS / "a640/to-stock-fastboot.py", out / "to-stock.log"]
            if args.return_current:
                reset.append("--end-session")
            subprocess.run(reset, check=True)
        ready(out, kit, proof, args.return_current)
        subprocess.run([sys.executable, kit / "boot-ufs.py", kit, "--serial", "xnuloader",
                        "--seconds", "0", "--out", out], check=True)
        if getvar(out, "xnuloader", "usb").split()[0] != "rx2":
            raise ValueError("Loader lost the rx2 transport after boot")
        time.sleep(args.capture_after)
        subprocess.run([sys.executable, CEPHEUS / "capture-live.py", out / "live"], check=True)
        result.update(check_capture(out, kit, proof), restored=True)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError) as exc:
        result["error"] = str(exc)
        print(exc, file=sys.stderr)
    finally:
        (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    if result["restored"]:
        print(f"Verified running buttons-v2 on UFS. Evidence: {out}", flush=True)
    return 0 if result["restored"] else 1


if __name__ == "__main__":
    sys.exit(main())
