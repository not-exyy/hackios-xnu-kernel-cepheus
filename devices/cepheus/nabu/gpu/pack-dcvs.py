#!/usr/bin/env python3
"""Build a finite, read-only Mi 9 A640 DCVS diagnostic for a640/run.py. No USB access."""
import argparse
import json
import os
import re
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
kit = runpy.run_path(str(HERE.parent / "pack-kit.py"))
require, digest, record = kit["require"], kit["digest"], kit["record"]
INPUT = kit["INPUT"]
PORT = INPUT.parent / "cepheus-a640-vayu-port"
GX = PORT / "native-ca-settings-gx345-20261216-kit"
GX_MANIFEST = "d0a8809d7dbad5c28fdde91a9290e21dd7f848cbae7592ba775e7b0588b43bfd"
LOADER = "cepheus-ufs-loader.img"
LOADER_HASH = "13898e98966061fd8e2b926417fe3943a43c751b3bc0e548a4a08a3be7f01709"
RX2_MANIFEST = "cc2005b1351b764b98161ea15f1790f88b9dc7cf8be52741ee92b1f2e785ff8d"
DEFAULT = INPUT / "a640-dcvs-ro-kit"
TIMER = 265


def read_only_loader(base):
    # The 345 MHz experiment used an older System. Only its loader is reused.
    old = (GX / "manifest.json").read_bytes()
    require(digest(old) == GX_MANIFEST, "Unexpected GX reference")
    donor = json.loads(old)
    for name in ("gpt-install.bin", "platform.bin", "identity.bin", "flashboot.apfs"):
        require(record((GX / name).read_bytes()) == donor["files"][name] == base["files"][name],
                f"GX reference differs in {name}")
    loader = (GX / LOADER).read_bytes()
    require(digest(loader) == LOADER_HASH and record(loader) == donor["files"][LOADER], "GX loader mismatch")
    ro = PORT / "offline-upstream-20261215/rx2/ro"
    raw = (ro / "manifest.json").read_bytes()
    require(digest(raw) == RX2_MANIFEST, "RX2 manifest changed")
    policy = json.loads(raw)
    require(policy["image_sha256"] == LOADER_HASH and policy["lease_seconds"] == 300
            and policy["policy"] == {"mode": "read-only"} and policy["persist_logs"] is False
            and policy["rx2_sha256"] == base["openduet"]["sha256"]["local_rx2"]
            and digest((ro / "rx2/loader.efi").read_bytes()) == policy["rx2_sha256"],
            "Expected the same read-only RX2 with a 300-second lease")
    return loader


TOUCH = ("touch_lat=1 ftm5_probe=2 ftm5_trace=96 ftm5_timing=1 ftm5_defer_ready=1 ftm5_pins=1 "
         "ftm5_ramlog=1 ftm5_pre_power=1 ftm5_scl=2 ftm5_panel=1 ftm5_pmic=1 ftm5_boost=1").split()


def diagnostic_args(base, touch=False, sweep=False, boost=False, bandwidth=False, bench=False, ui_only=False, physical=False, long_load=False):
    # Input comes from a pinned, independently verified reference manifest.
    drop = {"gpu_lease_renew", "osm_ui", "button_actions", "touch_lat"}
    if touch:
        drop.remove("touch_lat")
    change = {"thermal": 1, "touchscreen": int(touch), "buttons": 0, "battery": 0}
    words = []
    for arg in base["bootargs"].split():
        key = arg.partition("=")[0]
        require(key not in {"a640_dcvs", "a640_sweep", "a640_touch_boost", "a640_bw", "a640_bench", "a640_ui_only", "a640_physical", "a640_soak", "a640_replay"},
                "Do not inherit GPU diagnostic settings")
        if key in drop or (not touch and key.startswith("ftm5_")):
            continue
        words.append(f"{key}={change[key]}" if key in change else arg)
    words.extend((f"a640_dcvs={1 + int(touch)}", "a640_queue=1"))
    require(not boost or (touch and not sweep), "Touch boost requires --touch without --sweep")
    if long_load:
        require(bench and not ui_only and not physical, "Long load is isolated from touch tests")
        words.append("a640_soak=180")
    if physical:
        require(bench and not ui_only, "Cannot mix physical-only and automated gestures")
        words.append("a640_physical=1")
    if ui_only:
        require(bench, "UI-only mode must use the paired test")
        words.append("a640_ui_only=1")
    if bench:
        require(touch and boost and bandwidth and not sweep, "Use only the complete timed benchmark")
        words.append("a640_bench=1")
    if bandwidth:
        require(bench or not (touch or sweep or boost), "Use the isolated bandwidth profile")
        words.append("a640_bw=1")
    if boost:
        words.append("a640_touch_boost=1")
    if sweep:
        words.append("a640_sweep=5")
    require([w for w in words if w.startswith(("touch_lat=", "ftm5_"))] == (TOUCH if touch else []),
            "Only the measured Mi 9 FTM5 startup sequence is allowed")
    if physical:
        words[words.index("ftm5_trace=96")] = "ftm5_trace=512"
    keys = [word.partition("=")[0] for word in words]
    forbidden = drop | {"bt", "bluetooth", "wcn3990_probe", "a640_gx", "a640_nabu", "gpu_lease_pa",
                        "gpu_lease_secs", "loader_return_after", "epoch"}
    required = (f"gpu=0 metal=1 adreno_native=7 thermal=1 touchscreen={int(touch)} buttons=0 battery=0 autounlock=0 "
                "wifi=0 modem=0 ufs=2 ufs_native=0 ufs_write=0 root_apfs=ufs_darwin haptic=0 cpufreq=0 ddr=0 "
                f"a640_dcvs={1 + int(touch)} a640_queue=1")
    require(len(keys) == len(set(keys)) and not forbidden.intersection(keys)
            and set(required.split()).issubset(words), "Conflicting or incomplete DCVS profile")
    return " ".join(words)


def bench_commands(ui_only=False, locked=False):
    if locked:
        require(ui_only, "Lock screen requires the isolated profile")
        # Same DOWN sequence and 21 s guard as the home-screen run. Keep
        # the lock screen in place by returning to the origin before UP.
        # Let the phone settle between DOWN 8 and 9. Use only a tiny motion
        # on the two frequency transitions, outside the measured windows.
        rows = []
        for i in range(1, 23):
            # Start the high block after SpringBoard settles (~235 s after
            # boot). Leave 1.25 s per gesture, including the 500 ms tail.
            second = 150 + 5*(i-1) if i <= 8 else 205 + 1.25*(i-9)
            end = "0.98" if i in (9, 17) else "0.83"
            rows.append(f"/hakios/bin/rwtouch wait {second:g} zigzag 0.50 0.99 {end} 192 1 16 &\n")
        return "".join(rows).encode("ascii")
    # A single relative clock for each left/right pair. No taps on icons.
    rows = [f"wait {second} flick 0.50 0.99 0.50 0.20 220" for second in (94, 108)]
    # Delay the paired runs until the background services have settled.
    for i in range(10):
        rows.append(f"wait {(157 if ui_only else 117) + 5 * i} flick 0.91 0.70 0.09 0.70 230 "
                    "wait 2 flick 0.09 0.70 0.91 0.70 230")
    return "".join(f"/hakios/bin/rwtouch {args} &\n" for args in rows).encode("ascii")


def passive_root(seed, base, work, bench=False, ui_only=False, locked=False, long_load=False, *, staged=INPUT):
    api, entries, rc, clean = kit["passive_entries"](seed, base, staged)
    if long_load:
        # PID 1 has a built-in sleep. No touch helper, background timer
        # or launchd client can compete with the 180 s pre-client sweep.
        require(not bench and b"sleep\0" in entries["/sbin/init"].data, "Expected built-in delay")
        clean = b"sleep 180\n" + clean
    if bench:
        require((b"zigzag" if locked else b"flick") in entries["/bin/rwtouch"].data, "Missing replay tool")
        clean = clean.replace(b"exec /sbin/launchd.darwin", bench_commands(ui_only, locked) + b"exec /sbin/launchd.darwin")
    entries["/etc/rc"] = rc._replace(data=clean)
    target = work / "quiet.apfs"
    api["write_root"](entries, work, target)
    require(api["read_root"](target) == entries, "DCVS RAM root readback mismatch")
    return target.read_bytes()


def check_dcvs(kernel, base):
    kit["check_kernel"](kernel, base["files"]["kernel.macho"]["sha256"])
    require(b"nabu-dcvs:" in kernel and b"a640_dcvs" in kernel, "Rebuild Darwin with the DCVS driver")


def pack(xnu, deps, dest, touch=False, sweep=False, boost=False, bandwidth=False, bench=False, ui_only=False, physical=False, locked=False, long_load=False, *, staged=INPUT):
    require(not locked or (bench and ui_only and not physical), "Conflicting lock screen profile")
    seed, base = kit["reference"]()
    require(not dest.exists() and not dest.is_symlink() and not any(
        p in dest.parents for p in (seed, GX, INPUT / "openduet-metal-ro-kit", xnu, deps)),
        "Use a fresh destination outside the reference and build trees")
    kernel = (xnu / "BUILD/obj/mach.development.bcm2837").read_bytes()
    check_dcvs(kernel, base)
    args = diagnostic_args(base, touch, sweep, boost, bandwidth, bench, ui_only, physical, long_load)
    # Never package a stale instrumented kernel as a physical-only kit.
    replay = os.environ.get("A640_PAIR_SHA256", "")
    require(bool(replay) == (b"nabu-replay:" in kernel or b"a640_replay" in kernel), "Unexpected replay kernel or missing replay build")
    if replay:
        require(physical and re.fullmatch(r"[a-f0-9]{64}", replay) and
                b"nabu-replay: armed trace=" + replay.encode() in kernel and b"a640_replay" in kernel,
                "Invalid replay profile or trace")
        args += " a640_replay=1"
    loader = read_only_loader(base)
    if long_load:
        require(b"a640_soak" in kernel and b"nabu-pace:" in kernel, "Rebuild with the sustained load profile")
    if physical:
        require(b"nabu-ui: physical-only" in kernel and b"a640_physical" in kernel and
                b"nabu-cue:" in kernel and b"ftm5: extended ui" in kernel,
                "Missing standalone FTM5+BW mode")
    if ui_only:
        require(b"nabu-ui: isolated" in kernel and b"a640_ui_only" in kernel, "Missing isolated UI profile")
    if bench:
        require(all(m in kernel for m in (b"nabu-soak:", b"nabu-rate:", b"nabu-ui: down=", b"a640_bench")),
                "Missing soak, clock or touch probes")
    if bandwidth:
        require(all(marker in kernel for marker in (b"a640_bw", b"nabu-blit:", b"nabu-bw: ca")),
                "Rebuild with the GPU interconnect and load probe")
        target = runpy.run_path(str(HERE / "verify-bw-table.py"))
        target["verify_dtb"]()
        for file, key, numbers in [("nabu-bw-table.h", "v640_ib_kbps", target["IB"]),
                                   ("nabu-bw-table.h", "v640_bw_row", target["BW"]),
                                   ("nabu-dcvs.h", "v640_bw_hz", target["HZ"])]:
            data = (HERE / file).read_text().split(key + "[] = {", 1)
            require(len(data) == 2 and list(map(int, re.findall(r"\d+", data[1].split("}", 1)[0]))) == numbers,
                    "Driver and physical DTB mismatch: " + key)
    if boost:
        require(b"a640_touch_boost" in kernel and b"nabu-input:" in kernel, "Rebuild with the FTM5 activity hook")
    if touch or sweep:
        require(b"a640_sweep" in kernel and b"nabu-perf:" in kernel, "Rebuild with the extended DCVS driver")
    board = xnu / "bsd/dev/board"
    config = (board / "kconfig.h").read_bytes()
    if touch:
        require(b"#define CONFIG_TOUCH_FTM5_CEPHEUS 1" in config.splitlines(), "Missing FTM5")
    for symbol in ("ADRENO_A6XX", "QCOM_UFS", "QCOM_THERMAL", "LOADER_RETURN"):
        require(f"#define CONFIG_{symbol} 1".encode() in config.splitlines(), f"Missing CONFIG_{symbol}")
    log = (deps / "build.log").read_bytes()
    require(log.strip() and b": error:" not in log and b"*** Error" not in log, "Check the kernel build log")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        work = Path(tmp)
        stage = work / "kit"
        stage.mkdir()
        sources = kit["native_sources"](board, work)
        updates = {LOADER: loader, "kernel.macho": kernel, "kernel-build.log": log, "kconfig.h": config,
                   "bootargs.txt": (args + "\n").encode(), "root.apfs": passive_root(seed, base, work, bench and not (physical or long_load), ui_only, locked, long_load, staged=staged)}
        files = {}
        for name, info in base["files"].items():
            data = updates[name] if name in updates else (seed / name).read_bytes()
            require(name in updates or record(data) == info, f"Reference changed during packaging: {name}")
            (stage / name).parent.mkdir(parents=True, exist_ok=True)
            (stage / name).write_bytes(data)
            files[name] = record(data)
        require(updates.keys() <= files.keys(), "Missing replacement slot")
        (stage / "native-source").mkdir()
        for name, data in sources.items():
            (stage / name).write_bytes(data)
        manifest = {k: base[k] for k in ("stage", "system_sha256_from_ufs_install_proof", "audio")}
        manifest.update(bootargs=args, continuous_session=False, persistent_data=False,
                        hardware_validation=kit["UNTESTED"], reference_manifest_sha256=kit["REFERENCE"],
                        loader_manifest_sha256=GX_MANIFEST, rx2_manifest_sha256=RX2_MANIFEST,
                        lease_seconds=300, return_after_seconds=TIMER,
                        ram_root={"source_sha256": digest((staged / "root.apfs").read_bytes()),
                                  "change": ("RAM only, sleep 180 before launchd, no injected input" if long_load else
                                             "RAM only, 22 lock screen pulls (delayed)" if locked else
                                             "RAM only, 2 unlock gestures and 10 home page pairs" if bench and not physical else
                                             "Removed rwtouch job from /etc/rc")},
                        files=files, native_sources={name: record(data) for name, data in sources.items()})
        if replay:
            manifest["input_replay"] = dict(sha256=replay, mode="driver-only", ui_injection=False,
                                            source="mi9-motion-pair-watch-slow-20261224", contacts=[3, 4], events=80)
        for section in ("files", "native_sources"):
            for name, info in manifest[section].items():
                require(record((stage / name).read_bytes()) == info, f"Readback mismatch in {name}")
        (stage / "manifest.json").write_bytes(kit["encoded"](manifest))
        stage.rename(dest)
    print(dest)
    delay = 249 if long_load else 143 if ui_only else 141 if bench and not physical else 205
    print(f"Finite RX2 test only. Use a640/run.py with --return-after {TIMER} and --capture-after {delay}.")
    if ui_only:
        print("Then immediately run collect-fps.py with this kit and the same output directory.")
    print("The 420-second default and continuous mode are incompatible. No phone was accessed.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="XNU_SRC")
    parser.add_argument("deps", type=Path, help="XNUDEPS")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--staged-root", type=Path, default=INPUT)
    parser.add_argument("--touch", action="store_true", help="enable physical FTM5 and up to 32 runtime cycles")
    parser.add_argument("--sweep", action="store_true", help="measure 427/499.2/585 MHz only before CP startup")
    parser.add_argument("--boost", action="store_true", help="gate runtime promotions on physical FTM5 activity")
    parser.add_argument("--bandwidth", action="store_true", help="test GMU bandwidth and loaded GX, no input")
    parser.add_argument("--bench", action="store_true", help="bounded 45 s soak, paired UI and physical FTM5")
    parser.add_argument("--ui-only", action="store_true", help="paired UI on a fresh boot, skipping long load")
    parser.add_argument("--physical", action="store_true", help="only real FTM5 events, no scripted gestures")
    parser.add_argument("--locked", action="store_true", help="paired return gestures on the lock screen")
    parser.add_argument("--long-load", action="store_true", help="isolated 180 s GPU load, no gestures")
    options = parser.parse_args()
    if options.locked:
        options.ui_only = True
    if options.ui_only or options.physical or options.long_load:
        options.bench = True
    if options.bench:
        if options.touch or options.sweep or options.boost or options.bandwidth:
            parser.error("--bench selects all of its own flags")
        options.touch = options.boost = options.bandwidth = True
    if (options.touch or options.sweep or options.bandwidth or options.boost) and not options.out:
        parser.error("Choose a fresh --out for an extended profile")
    try:
        pack(options.xnu.resolve(), options.deps.resolve(), (options.out or DEFAULT).resolve(),
             options.touch, options.sweep, options.boost, options.bandwidth, options.bench, options.ui_only, options.physical, options.locked, options.long_load,
             staged=options.staged_root)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.error(str(error))
