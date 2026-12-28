#!/usr/bin/env python3
"""Package an untested Mi 9 Darwin RAM candidate and check it offline. No USB access."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]
A640 = HERE.parent / "a640"
INPUT = TOP / "build/cepheus-nabu"
PROFILE = A640 / "metal-run-openduet-080.json"
REFERENCE = "7ddb53e2c25ca8439f9a6d585ea1542cd020e0d1a2071fdc1ac739d956859e91"
UNTESTED = "Experimental Darwin RAM candidate. No hardware validation for this build."
EXTRA = "bt=-1 wcn3990_probe=1 a640_queue=1 a640_interactive=1 a640_touch_boost=1"
VENUS_LOADER4 = ("36ecbd81d81ae179eac36538ee026f5d88822dfb1a8ac26df4747a882bc5f179",
                 "be4af9df372c6cf0fd5178ab14fdacfb337f04346b21a7182806d7ac5b9e7eb6")
sys.dont_write_bytecode = True


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(data):
    return sha256(data).hexdigest()


def record(data):
    return {"bytes": len(data), "sha256": digest(data)}


def encoded(obj):
    return (json.dumps(obj, indent=2) + "\n").encode()


def reference():
    profile = json.loads(PROFILE.read_bytes())
    seed = (TOP / profile["kit"]).resolve()
    data = (seed / "manifest.json").read_bytes()
    require(digest(data) == profile["manifest_sha256"] == REFERENCE, "Unexpected OpenDuet manifest")
    manifest = json.loads(data)
    duet = manifest["openduet"]
    require(profile["persistent_data"] is False and manifest.get("storage_write") is None
            and manifest["stage"] == "native-ca" and manifest["continuous_session"] is True
            and duet["ram_load_only"] is True and duet["storage"] == "read-only"
            and duet["sha256"]["boot_image"] == manifest["files"]["cepheus-ufs-loader.img"]["sha256"],
            "Expected the read-only OpenDuet RAM profile")
    for section in ("files", "native_sources"):
        for name, info in manifest[section].items():
            path = seed / name
            require(not path.is_symlink() and seed in path.resolve().parents and record(path.read_bytes()) == info,
                    f"Reference mismatch in {name}")
    proof = json.loads((seed / "ufs-install-proof.json").read_bytes())
    require(proof["partition"] == "darwin" and proof["readback_matches"] is True
            and proof["gpt_unchanged_after_write"] is True and proof["source_bytes"] == proof["readback_bytes"]
            and proof["source_sha256"] == proof["readback_sha256"] == manifest["system_sha256_from_ufs_install_proof"],
            "UFS System proof mismatch")
    return seed, manifest


def bootargs(seed, manifest):
    original = (seed / "bootargs.txt").read_text().strip()
    require(original == manifest["bootargs"], "Boot arguments differ from manifest")
    # Keep FTM5 operation and timestamps. Omit only the optional raw packet
    # dump and timing instrumentation in the normal profile.
    words = [w for w in (original + " " + EXTRA).split() if w not in {"ftm5_trace=96", "ftm5_timing=1"}]
    keys = [word.partition("=")[0] for word in words]
    require(len(keys) == len(set(keys)) and not {"bluetooth", "a640_nabu", "loader_return_after", "epoch"} & set(keys),
            "Duplicate or disallowed boot argument")
    required = "ufs_write=0 ufs=2 ufs_native=0 root_apfs=ufs_darwin wifi=0 modem=0 touchscreen=1"
    require(set((required + " " + EXTRA).split()) <= set(words), "Missing read-only diagnostic options")
    return " ".join(words)


def check_live_root(kit, files):
    root = json.loads((kit / "bt-root.json").read_bytes())
    app = runpy.run_path(str(HERE / "prepare-camera-app.py"))
    test = root["camera_test"]
    require(root["root_sha256"] == files["root.apfs"]["sha256"]
            and root["venus_firmware"] == runpy.run_path(str(HERE / "venus-firmware.py"))["HASHES"]
            and root["rc_sha256"] == test["rc_sha256"] == digest(app["BASE"] + app["EXEC"])
            and test["scenario"] == "manual" and test["job"] is None and "exporter_sha256" not in test
            and test["photo_shutter"] is False and test["lens_switch"] is False
            and test["rear_avc"] == "0" and test["physical_sensor"] == app["SENSORS"]["main"]
            and test["library_sha256"].keys() == {app["CAPTURE"], app["CAMAPP"]},
            "Unexpected manual Camera root, Venus firmware or automated input")
    # Inspect the actual APFS contents without mounting the image. This path
    # also works with the Mac system Python used by the Finder launcher.
    apfs = runpy.run_path(str(TOP / "tools/apfs/apfs.py"))
    image = apfs["Container"](str(kit / "root.apfs"))
    try:
        volume = apfs["pick_volume"](image, "hakios")
        require(volume.lookup(app["EXPORT_PATH"]) is None, "Unexpected automatic movie exporter")
        expected = {"/etc/rc": test["rc_sha256"], **test["library_sha256"], **app["REAR_TABLES"],
                    "/fw/camera-s5k3t1.tab": app["FILES"]["/fw/camera-s5k3t1.tab"]}
        expected.update({"/fw/" + name: value for name, value in root["venus_firmware"].items()})
        for path, value in expected.items():
            item = volume.lookup(path)
            require(item and item[1] == 8, f"Missing manual Camera file {path}")
            data = volume.inode(item[0]).contents()
            require(digest(data) == value, f"Manual Camera root mismatch in {path}")
            if path == app["CAPTURE"]:
                require(b"venus-app: configuration=" in data and b"movie CPU lease rejected" in data
                        and app["STREAM_PROFILES"]["main"] in data, "Missing Venus capture or movie clock")
            elif path == app["CAMAPP"]:
                require(b"cepheus physical ports wide=" in data and
                        b"cepheus stock video available for ordinary scene connections" not in data,
                        "Manual Camera cannot use a forced launch shortcut")
    finally:
        image.close()


def validate_live_venus(kit, config, manifest):
    """Check a hash-verified launcher's manual profile before touching USB."""
    require(config.get("camera_live_venus") is True and config["persistent_data"] is False
            and config["interactive"] is True and config["touchscreen"] == 1
            and manifest.get("storage_write") is None and manifest["continuous_session"] is True
            and manifest["reference_manifest_sha256"] == REFERENCE and manifest["stage"] == "native-ca"
            and manifest["interactive_gpu"] is False and manifest["automatic_ui_input"] is False
            and manifest["physical_buttons"] is True and manifest["physical_touch"] is True
            and manifest["camera_probe"] == "camera-live" and manifest["camera_app_scenario"] == "manual"
            and manifest["camera_af"] == 2 and manifest["camera_sensor"] == "main"
            and manifest["camera_clock"] is True and manifest["camera_front_capability"] is True
            and manifest["venus_probe"] is True and manifest["venus_stage"] == 21
            and not {"camera_main_video", "input_replay", "venus_early", "venus_sensor"} & manifest.keys(),
            "Expected the manual, read-only Venus stage 21 Camera profile")
    files = manifest["files"]
    required = {"kernel.macho", "root.apfs", "bootargs.txt", "bt-root.json", "cepheus-ufs-loader.img",
                "flashboot.apfs", "identity.bin", "platform.bin", "gpt-install.bin", "ufs-install-proof.json"}
    require(required <= files.keys() and manifest["native_sources"], "Incomplete manual Camera kit")
    duet = manifest["openduet"]
    require((files["cepheus-ufs-loader.img"]["sha256"], digest(encoded(duet))) == VENUS_LOADER4
            and duet["storage"] == "read-only" and duet["ram_load_only"] is True and duet["control"] is False
            and files["flashboot.apfs"]["sha256"] == "650fe26913d7f53852de723d12b232a532f51b821bc7f66408657be27ddd94b2",
            "Expected the verified read-only RX2 and RAM bootstrap")
    proof = json.loads((kit / "ufs-install-proof.json").read_bytes())
    require(files["gpt-install.bin"]["sha256"] == runpy.run_path(str(HERE.parent / "ufs_var.py"))["GPT_SHA256"]
            and proof["device_serial"] and proof["device_serial"] == os.environ.get("FASTBOOT_SERIAL") and proof["partition"] == "darwin"
            and proof["gpt_unchanged_after_write"] is True and proof["readback_matches"] is True
            and proof["readback_bytes"] == proof["source_bytes"]
            and proof["source_sha256"] == proof["readback_sha256"] == manifest["system_sha256_from_ufs_install_proof"],
            "Unexpected Mi 9 GPT or UFS installation proof")
    words = manifest["bootargs"].split()
    keys = {word.partition("=")[0] for word in words}
    mic = manifest.get("camera_mic", 0)
    require(type(mic) is int and mic in (0, 4), "Unexpected manual microphone mode")
    wanted = ("ufs_write=0 ufs=2 ufs_native=0 root_apfs=ufs_darwin var_store=1 wifi=0 modem=0 "
              f"cam=5 cam_clock=1 cam_rear_af=2 cam_rear=1 cam_front=1 venus_probe=1 venus_stage=21 adsp=1 sound=4 mic={mic} "
              "thermal=2 cpufreq=0 ddr=0 cpus=7 bootcpu=7 touchscreen=1 buttons=1 button_actions=1 "
              "ftm5_probe=2 ftm5_ramlog=1 ftm5_pre_power=1 ftm5_boost=1 gpu_lease_renew=1 "
              "metal_procs=backboardd,cameracaptured")
    forbidden = {"a640_interactive", "a640_touch_boost", "a640_replay", "a640_dcvs", "osm_ui", "osm_ui_ro",
                 "osm_test", "osm_ro", "cam_sensor", "cam_fake", "cam_pattern", "cam_after", "loader_return_after", "epoch"}
    require(len(keys) == len(words) and set(wanted.split()) <= set(words) and not forbidden & keys
            and (kit / "bootargs.txt").read_bytes() == (" ".join(words) + "\n").encode()
            and len(("loader_return_after=0 epoch=9999999999 " + manifest["bootargs"]).encode()) + 124 <= 1023,
            "Conflicting manual Camera boot arguments")
    check_live_root(kit, files)
    kernel = (kit / "kernel.macho").read_bytes()
    require(not mic or b"mic: Tavil /dev/hakios-mic ready" in kernel, "Missing Tavil HAL interface")
    require(all(marker in kernel for marker in (b"osm-cam: manual=", b"venus-app: ready=", b"darwin-venus")),
            "Missing manual Venus driver or thermal controller")


def check_root(seed, manifest, directory, *, faceid=False):
    # Reconstruct the expected file map, including permissions and ownership.
    api = runpy.run_path(str(HERE / "prepare-bt.py"))
    files = api["extract"](api["BTFM"].read_bytes())
    apfs = runpy.run_path(str(HERE.parent / "prepare-clock-root.py"))
    expected = apfs["read_root"](seed / "root.apfs")
    require(not files.keys() & expected.keys(), "Unexpected existing firmware in the seed")
    expected.update({name: apfs["Entry"](0o100644, 0, 0, data) for name, data in files.items()})
    root = directory / "root.apfs"
    bt = json.loads((directory / "bt-root.json").read_bytes())
    require(bt == {"btfm_sha256": api["DIGEST"], "source_sha256": manifest["files"]["root.apfs"]["sha256"],
                   "root_sha256": bt["root_sha256"] if faceid else digest(root.read_bytes()),
                   "entries": len(expected), "added": {name: digest(data) for name, data in files.items()}},
            "BT root report mismatch")
    if faceid:
        faceid_report = runpy.run_path(str(HERE / "prepare-faceid.py"))["apply"](expected)
        report = json.loads((directory / "faceid-root.json").read_bytes())
        require(report == dict(faceid_report, source_sha256=bt["root_sha256"], root_sha256=digest(root.read_bytes())),
                "RAM root Face ID report mismatch")
    require(apfs["read_root"](root) == expected, "Unexpected changes in RAM root")


def passive_entries(seed, base, staged=INPUT, *, faceid=False):
    # Physical touch disabled does not suppress rwtouch writes to /dev/darwin-touch.
    check_root(seed, base, staged, faceid=faceid)
    api = runpy.run_path(str(HERE.parent / "prepare-clock-root.py"))
    root = staged / "root.apfs"
    entries = api["read_root"](root)
    rc = entries["/etc/rc"]
    lines = rc.data.splitlines(keepends=True)
    kept = [line for line in lines if not line.startswith(b"/hakios/bin/rwtouch ")]
    clean = b"".join(kept)
    require(len(lines) == len(kept) + 1 and clean == (
        b"/hakios/bin/cepheus-ca-resources --audio-hal --ringtones\n"
        b"/hakios/bin/cepheus-ca-load 135 10 15 &\n"
        + (b"/hakios/bin/faceunlockd &\n" if faceid else b"")
        + b"exec /sbin/launchd.darwin\n"), "Unexpected RAM root startup jobs")
    return api, entries, rc, clean


def interactive_root(seed, base, work, staged, *, faceid=False, camera_probe=False, camera_app=False,
                     camera_video=False, camera_sensor=None, manual=False):
    api, entries, rc, clean = passive_entries(seed, base, staged, faceid=faceid)
    if camera_probe:
        table = runpy.run_path(str(HERE / "prepare-faceid.py"))["camera_table"]()
        require("/fw/camera-s5k3t1.tab" not in entries, "Camera table already present in seed")
        entries["/fw/camera-s5k3t1.tab"] = api["Entry"](0o100644, 0, 0, table)
    rear_tables = {}
    venus = {}
    if os.environ.get("CEPHEUS_VENUS_PROBE") == "1":
        require(camera_sensor == "main" and camera_app and
                (not manual or os.environ.get("CEPHEUS_VENUS_STAGE") == "21"),
                "Only the Venus recording service supports manual Camera")
        for filename, payload in runpy.run_path(str(HERE / "venus-firmware.py"))["load"]().items():
            path = "/fw/" + filename
            require(path not in entries, "Duplicate Venus firmware")
            entries[path] = api["Entry"](0o100644, 0, 0, payload)
            venus[filename] = digest(payload)
    main_video = os.environ.get("CEPHEUS_CAMERA_16_9") == "1"
    if main_video:
        require(camera_sensor == "main" and camera_video and not manual, "16:9 RAW is for rear video tests")
    if camera_sensor:
        modes = runpy.run_path(str(HERE / "rear-modes.py"))
        for key in ("main", "ultrawide"):
            path = "/fw/" + modes["table_name"](key)
            require(path not in entries, "Camera table already in seed")
            payload = modes["camera_table"]("main-video" if main_video and key == "main" else key)
            entries[path] = api["Entry"](0o100644, 0, 0, payload)
            rear_tables[path] = digest(payload)
    if os.environ.get("CEPHEUS_CAMERA_TUNING") == "1":
        require(camera_sensor and camera_app, "Semco tuning requires the rear app or live profile")
        tuning = runpy.run_path(str(HERE / "rear-tuning.py"))
        for key in ("main", "ultrawide"):
            path = "/fw/" + tuning["tuning_name"](key)
            require(path not in entries, "Camera tuning already in seed")
            payload = tuning["camera_tuning"](key)
            entries[path] = api["Entry"](0o100644, 0, 0, payload)
            rear_tables[path] = digest(payload)
    entries["/etc/rc"] = rc._replace(data=clean)
    if camera_app:
        camera = runpy.run_path(str(HERE / "prepare-camera-app.py"))
        libraries = camera["build_libraries"](work, video=camera_video, sensor=camera_sensor, manual=manual)
        exporter = camera["build_exporter"](work) if camera_video else None
        camera_report = camera["apply"](entries, libraries, exporter, sensor=camera_sensor, main_video=main_video)
        if manual:
            # Keep the stock Camera client, resources, touchscreen and keys.
            # No timed gestures, movie exporter or location prompt automation.
            entries["/etc/rc"] = rc._replace(data=clean)
            camera_report.update(job=None, scenario="manual", photo_shutter=False, lens_switch=False,
                                 rc_sha256=digest(clean))
            if venus:
                camera_report["rear_avc"] = os.environ["CEPHEUS_CAMERA_AVC"]
        clean = entries["/etc/rc"].data
    target = work / "interactive.apfs"
    api["write_root"](entries, work, target)
    require(api["read_root"](target) == entries, "Interactive RAM root readback mismatch")
    root = target.read_bytes()
    report = json.loads((staged / "bt-root.json").read_bytes())
    report.update(root_sha256=digest(root), rc_sha256=digest(clean),
                  before_rc_sha256=digest(rc.data), change="Removed rwtouch job from /etc/rc")
    if venus:
        report["venus_firmware"] = venus
    if rear_tables:
        report["rear_tables"] = rear_tables
    if camera_app:
        report.update(change="Interactive Camera without synthetic input" if manual else
                      "Staged the Camera app test in /etc/rc", camera_test=camera_report)
    return root, encoded(report)


def check_kernel(data, reference_hash, *, camera=False):
    require(digest(data) != reference_hash, "Refusing to reuse the reference kernel")
    magic, cpu, _, kind, count, size, _, _ = struct.unpack_from("<8I", data)
    require((magic, cpu, kind) == (0xfeedfacf, 0x100000c, 2) and 0 < count <= size // 8
            and 32 + size <= len(data), "Expected an arm64 Mach-O executable")
    pos = 32
    segments = set()
    for _ in range(count):
        cmd, length = struct.unpack_from("<II", data, pos)
        require(length >= 8 and pos + length <= 32 + size, "Malformed load command")
        if cmd == 0x19:  # LC_SEGMENT_64
            require(length >= 72, "Truncated segment command")
            name, offset, length_on_disk = struct.unpack_from("<16s16xQQ", data, pos + 8)
            require(offset + length_on_disk <= len(data), "Truncated Mach-O segment")
            segments.add(name.rstrip(b"\0"))
        pos += length
    require(pos == 32 + size and {b"__TEXT", b"__LINKEDIT"} <= segments, "Incomplete kernel")
    markers = ("Darwin Kernel Version", "QUPv3 wrapper 2 S3 (SE13)", "wcn3990_probe", "fb_warmth",
               "a640_queue", "doorbell_to_start_us", "a640_nabu", "adreno_native")
    if camera:
        markers += ("S5K3T1", "camera-s5k3t1.tab", "RWCTAB02", "darwin-camera")
    for marker in markers:
        require(marker.encode() in data, f"Kernel lacks {marker}")


def native_sources(board, temp):
    expected = temp / "expected"
    runpy.run_path(str(HERE / "gpu/prepare-native.py"))["stage"](expected)
    result = {}
    for path in sorted(expected.iterdir()):
        data = (board / "a640-native" / path.name).read_bytes()
        require(path.read_bytes() == data, f"Native engine mismatch in {path.name}")
        result["native-source/" + path.name] = data
    return result


def pack(xnu, deps, dest, staged=INPUT, *, faceid=False, camera_probe=0, camera_settle=None,
         camera_seconds=None, camera_video=False, camera_sensor=None, camera_af=0, manual=False):
    seed, base = reference()
    require(not dest.exists() and seed not in dest.parents, "Choose a new directory outside the reference kit")
    kernel = (xnu / "BUILD/obj/mach.development.bcm2837").read_bytes()
    require(b"nabu-interactive: baseline" in kernel, "Missing interactive GPU driver")
    replay = os.environ.get("A640_INTERACTIVE_REPLAY")
    long_replay = os.environ.get("A640_LONG_REPLAY") == "1"
    require(not long_replay or replay, "Long replay requires A640_INTERACTIVE_REPLAY")
    plan = None
    if replay:
        pin = runpy.run_path(str(HERE / "gpu/build-pair-replay.py"))
        require(replay == pin["SHA"] and replay.encode() in kernel and
                b"nabu-replay:" in kernel and b"a640_replay" in kernel,
                "Unexpected driver replay build")
        armed = b"nabu-replay: armed trace=" + replay.encode() + b" long=1 blocks=%u series=%u"
        if long_replay:
            plan = runpy.run_path(str(HERE / "gpu/build-long-replay.py"))["PLAN"]
            require(armed in kernel and b"nabu-replay: align block=%u kind=%s" in kernel and
                    b"nabu-replay: power=0 at=%llu" in kernel and
                    b"nabu-replay: power=1 at=%llu" in kernel and
                    b"nabu-lease: renew at=%llu done=%llu" in kernel and
                    b"nabu-interactive-busy: at=%llu" in kernel,
                    "Unexpected long replay build")
        else:
            require(b"nabu-replay: armed trace=" + replay.encode() + b" long=1" not in kernel,
                    "Long replay kernel needs A640_LONG_REPLAY=1")
    else:
        require(b"nabu-replay:" not in kernel and b"a640_replay" not in kernel,
                "Driver replay kernel cannot be used in a standard kit")
    require(not (faceid or camera_probe) or not replay, "Camera and Face ID are separate from GPU replay")
    check_kernel(kernel, base["files"]["kernel.macho"]["sha256"], camera=faceid or camera_probe)
    board = xnu / "bsd/dev/board"
    config = (board / "kconfig.h").read_bytes()
    def symbols(header):
        return {key: value for _, key, value in (line.split() for line in header.splitlines()
                                                if line.startswith(b"#define CONFIG_"))}

    expected = symbols((seed / "kconfig.h").read_bytes())
    expected.update({b"CONFIG_BT_WCN_UART": b"1", b"CONFIG_BT_CEPHEUS": b"1"})
    if faceid or camera_probe:
        expected[b"CONFIG_CAMERA_SM8150"] = b"1"
    actual = symbols(config)
    if not (faceid or camera_probe) and b"CONFIG_CAMERA_SM8150" not in expected:
        # The updated generator emits a disabled symbol absent in the original kit.
        if actual.get(b"CONFIG_CAMERA_SM8150") == b"0":
            del actual[b"CONFIG_CAMERA_SM8150"]
    require(actual == expected, "Unexpected OpenDuet kernel configuration for this profile")
    log = (deps / "build.log").read_bytes()
    require(log.strip() and b"*** Error" not in log and b": error:" not in log, "Check the kernel build log")
    args = bootargs(seed, base) + (" a640_replay=1" if replay else "")
    require(camera_probe in (0, 1, 2, 4, 5), "Unsupported camera diagnostic")
    require(not camera_video or camera_probe == 5, "Movie recording requires the Camera app profile")
    require(camera_settle is None or (camera_probe == 4 and 1 <= camera_settle <= 255),
            "Camera settle override requires a physical frame probe and one byte of ticks")
    require(camera_seconds is None or (camera_probe == 4 and camera_settle is None and 1 <= camera_seconds <= 120),
            "Timed capture requires the physical frame probe with stock PHY timing and 1–120 seconds")
    if camera_seconds is not None:
        require(b"cam_seconds\0" in kernel and b"camera: sustained result=" in kernel,
                "Kernel build does not support sustained camera capture")
    if camera_probe in (2, 4):
        # The resident loader can stage a capture only after XNU returns.
        # Native Metal would cold-reset the device and discard the recording.
        remove = {"metal", "adreno_native", "gpu_lease_renew", "a640_queue", "a640_interactive",
                  "a640_touch_boost", "adsp", "sound", "osm_ui", "autounlock"}
        args = " ".join(w for w in args.split() if w.partition("=")[0] not in remove)
        # RX2 provisions a GPU mailbox for any adreno_native argument, even 0.
        args += " metal=0 adsp=0 sound=0"
    require(not manual or (camera_probe == 5 and not camera_video and camera_sensor == "main"),
            "Interactive camera requires the three-port main profile")
    require(camera_af == 0 or (camera_sensor and camera_af in (1, 2) and
                              (camera_af == 1 or camera_probe == 5) and b"cam_rear_af" in kernel),
            "AF requires a rear camera. Lens control requires Camera.app")
    venus_probe = os.environ.get("CEPHEUS_VENUS_PROBE") == "1"
    venus_stage = os.environ.get("CEPHEUS_VENUS_STAGE", "0")
    camera_clock = os.environ.get("CEPHEUS_CAMERA_CLOCK") == "1"
    live_venus = manual and venus_probe
    mic = os.environ.get("CEPHEUS_CAMERA_MIC", "0")
    require(mic == "0" or (mic in ("2", "3", "4") and venus_stage == "21" and (mic == "4" or not manual)
                           and b"mic: Tavil" in kernel
                           and (mic == "2" or b"mic: Tavil /dev/hakios-mic ready" in kernel)
                           and {"adsp=1", "sound=4"} <= set(args.split())),
            "Camera microphone requires the Mi 9 Tavil kernel, ADSP, sound and Venus stage 21")
    if live_venus:
        require(venus_stage == "21" and camera_af == 2 and camera_clock and os.environ.get("CEPHEUS_CAMERA_AVC") == "0"
                and b"osm-cam: manual=" in kernel,
                "Manual Venus needs stage 21, AF=2, CLOCK=1, AVC=0 and the manual thermal controller")
        for flag in ("16_9", "SWITCH", "REVIEW", "VIDEO_ULTRA", "VIDEO_RETURN", "LONG", "WARMUP", "GEOMETRY",
                     "FAST_EXPORT", "TRIO"):
            require(os.environ.get("CEPHEUS_CAMERA_" + flag, "0") == "0", f"Unexpected manual camera option {flag}")
    require(venus_stage == "0" or (venus_stage in ("1", "2", "3", "4", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21")
            and venus_probe and (camera_video or live_venus) == (venus_stage == "21")
            and b"venus_stage" in kernel and b"venus-smmu: idle=" in kernel),
            "Need the matching Venus kernel and Camera profile")
    if venus_stage == "21":
        require(camera_sensor == "main" and b"venus-app: ready=" in kernel and b"darwin-venus" in kernel,
                "Need the hardware recording service")
    if venus_stage in ("15", "16", "17", "18", "19", "20"):
        require(camera_sensor == "main" and camera_probe == 5 and not camera_af
                and b"venus-sensor: export=" in kernel and b"venus-sensor: idle=" in kernel,
                "Need the private camera capture profile")
    if venus_stage in ("13", "14", "15", "16", "17", "18", "19", "20", "21"):
        require(b"venus-pace: samples=" in kernel and b"venus-pace: thermal stop" in kernel,
                "Missing Venus cadence or thermal guard")
    if venus_stage in ("11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21"):
        require(b"venus-cp: mapped=" in kernel and b"venus-cp: detached=" in kernel
                and b"venus-isolate: limit=" in kernel and b"venus-avc: abort_done=" in kernel
                and b"venus-avc: pool_released=" in kernel and b"venus-publish:" in kernel,
                "Missing PERSIST mapping or bounded Venus session")
    if venus_stage in ("4", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21"):
        require(b"venus-avc: adopt=" in kernel and b"venus-avc: nc_restored=" in kernel,
                "Missing Venus session client")
    if venus_stage in ("3", "4", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21"):
        require(b"venus-pas: prepared=" in kernel and b"venus-boot: SYS_INIT_DONE" in kernel,
                "Missing PAS 9 or HFI boot diagnostics")
    if venus_probe:
        require(camera_probe == 5 and camera_sensor == "main"
                and b"venus_probe" in kernel and b"venus: HFI offline_selftest=" in kernel,
                "Venus requires the diagnostic rear-camera kernel")
        args += " venus_probe=1"
        if venus_stage != "0":
            args += " venus_stage=" + venus_stage
    # Paired measurement of the same 61 s stream before the compositor
    # startup burst. Keep the 20 s default when comparing under UI load.
    early = os.environ.get("CEPHEUS_VENUS_EARLY") == "1"
    if early:
        require(venus_stage == "16" and b"cam_after" in kernel, "Expected the long IMX586 profile")
        args += " cam_after=9"
    if camera_clock:
        require((camera_video or venus_stage in ("15", "16", "17", "18", "19", "20", "21")) and camera_sensor == "main"
                and b"cam_clock" in kernel and (not manual or live_venus),
                "Camera clock requires a compatible rear video kernel")
        args += " cam_clock=1"
    if camera_af:
        args += f" cam_rear_af={camera_af}"
    if camera_sensor is not None:
        require(camera_sensor in ("main", "ultrawide") and camera_probe in (2, 4, 5)
                and camera_seconds is None and camera_settle is None and not faceid,
                "Invalid rear camera profile")
        require(all(marker in kernel for marker in (b"IMX586", b"IMX481", b"cam_rear", b"CAM_VDIG0")),
                "Rebuild with both rear cameras enabled")
        # The interactive build starts on darwin-sensor=main in the board DTS.
        if not manual:
            args += f" cam_sensor={camera_sensor}"
        if camera_probe == 4:
            args += " cam_keep_mb=32"
        if camera_probe == 5:
            args += " cam_rear=1"
    if camera_probe == 5:
        require(b"camera: cepheus capability camera-front" in kernel,
                "Kernel build does not publish the Mi 9 front camera capability")
        omit = {"fb_te_info", "touch_lat", "a640_interactive", "a640_touch_boost", "osm_ui", "button_actions"}
        replace = {"metal_procs=backboardd": "metal_procs=backboardd,cameracaptured",
                   "touchscreen=1": "touchscreen=0", "buttons=1": "buttons=0"}
        if manual:
            # Keep physical FTM5 and buttons. Camera OSM and touch DCVS
            # cannot own the thermal worker at the same time.
            omit = {"fb_te_info", "touch_lat", "wcn3990_probe"}
            if live_venus:
                omit.update(("osm_ui", "a640_interactive", "a640_touch_boost"))
            replace = {"metal_procs=backboardd": "metal_procs=backboardd,cameracaptured"}
        args = " ".join(
            replace.get(word, word) for word in args.split()
            if word.partition("=")[0] not in omit and (manual or not word.startswith("ftm5_"))
        )
        if camera_sensor == "main" and not manual:
            args += " touch_lat=1"
        args += " cam_front=1"
        if camera_video or live_venus:
            args += f" mic={mic}"
            if mic == "3":
                args += " mic_secs=5"
    if camera_probe:
        args += f" cam={camera_probe}"
    if camera_probe == 4:
        args += f" cam_seconds={camera_seconds}" if camera_seconds is not None else " cam_frames=1"
        if camera_settle is not None:
            args += f" cam_settle={camera_settle}"
    # This pinned RX2 adds 119 bytes to the supplied command line at boot.
    prefix = "loader_return_after=0 epoch=9999999999 "
    require(len((prefix + args).encode()) + 124 <= 1023, "Interactive boot command exceeds XNU limit")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        work = Path(tmp)
        stage = work / "kit"
        stage.mkdir()
        sources = native_sources(board, work)
        root, report = interactive_root(seed, base, work, staged, faceid=faceid, camera_probe=camera_probe,
                                        camera_app=camera_probe == 5, camera_video=camera_video,
                                        camera_sensor=camera_sensor, manual=manual)
        updates = {"kernel.macho": kernel, "kconfig.h": config, "kernel-build.log": log,
                   "bootargs.txt": (args + "\n").encode(), "root.apfs": root,
                   "bt-root.json": report}
        venus_loader = None
        if venus_stage in ("2", "3", "4", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21"):
            custom = Path(os.environ["CEPHEUS_VENUS_LOADER"])
            img = (custom / "cepheus-ufs-loader.img").read_bytes()
            meta = (custom / "openduet.json").read_bytes()
            legacy = ("88733432342f53bd0420112004ae6b3a9c999733950717eb14c6d16305529507",
                      "5748e762efa3de50ab0784b779ccd4c012b955b46bd8b935274880e7175294f9")
            live_export = ("0edc17bf75b8eae161fddc2e278c6978a7a72eb060a52e0e52572f928bc99add",
                           "1c30f74210ffa858fc2fb2a36cdcde66e429f60e7907ec57005c19a68468d1da")
            hashes = (digest(img), digest(meta))
            require(hashes == VENUS_LOADER4 or (int(venus_stage) <= 16 and hashes == live_export)
                    or (int(venus_stage) < 15 and hashes == legacy),
                    "Unexpected Venus OpenDuet RAM build")
            venus_loader = json.loads(meta)
            require(venus_loader["storage"] == "read-only" and venus_loader["ram_load_only"] is True
                    and not venus_loader["control"] and venus_loader["sha256"]["boot_image"] == digest(img),
                    "Expected the verified read-only RX2 with the PIL handoff")
            updates["cepheus-ufs-loader.img"] = img
        if faceid:
            updates["faceid-root.json"] = (staged / "faceid-root.json").read_bytes()
        files = {}
        for name in sorted(base["files"].keys() | updates.keys()):
            data = updates[name] if name in updates else (seed / name).read_bytes()
            if name not in updates:
                require(record(data) == base["files"][name], f"Reference changed during packaging: {name}")
            (stage / name).parent.mkdir(parents=True, exist_ok=True)
            (stage / name).write_bytes(data)
            files[name] = record(data)
        (stage / "native-source").mkdir()
        for name, data in sources.items():
            (stage / name).write_bytes(data)
        manifest = {key: base[key] for key in ("stage", "continuous_session", "system_sha256_from_ufs_install_proof",
                                               "audio", "openduet")}
        if venus_loader:
            manifest["openduet"] = venus_loader
        manifest.update(reference_manifest_sha256=REFERENCE, hardware_validation=UNTESTED,
                        bootargs=args, files=files, native_sources={k: record(v) for k, v in sources.items()})
        manifest["interactive_gpu"] = camera_probe in (0, 1)
        manifest["automatic_ui_input"] = camera_probe == 5
        if camera_sensor:
            manifest["camera_sensor"] = camera_sensor
            if os.environ.get("CEPHEUS_CAMERA_16_9") == "1":
                manifest["camera_main_video"] = True
            if mic != "0":
                manifest["camera_mic"] = int(mic)
            if venus_probe:
                manifest["venus_probe"] = True
                if venus_stage in ("17", "18", "19", "20"):
                    manifest["venus_sensor"] = "IMX481" if int(venus_stage) <= 18 else "S5K3T1"
                if venus_stage != "0":
                    manifest["venus_stage"] = int(venus_stage)
                    if early:
                        manifest["venus_early"] = True
            if camera_clock:
                manifest["camera_clock"] = True
            if camera_af:
                manifest["camera_af"] = camera_af
        if camera_probe:
            manifest["camera_probe"] = {
                1: "registers-read-only", 2: "sensor-id", 4: "sensor-frame", 5: "camera-app",
            }[camera_probe]
            if camera_probe in (2, 4):
                manifest.update(stage="camera", continuous_session=False)
            elif camera_probe == 5:
                manifest.update(stage="camera-app", camera_front_capability=True,
                                physical_touch=False, physical_buttons=False,
                                camera_app_scenario="video" if camera_video else "direct-preview")
        if manual:
            manifest.update(stage="native-ca", camera_probe="camera-live", interactive_gpu=not live_venus,
                            automatic_ui_input=False, physical_buttons=True, physical_touch=True,
                            camera_app_scenario="manual")
        if camera_seconds is not None:
            manifest.update(camera_probe="sensor-stream", camera_capture_seconds=camera_seconds)
        if faceid:
            manifest["experimental_faceid"] = True
        if replay:
            meta = dict(sha256=replay, mode="driver-only", ui_injection=False,
                        source=pin["SOURCE"], contacts=[3, 4], events=80)
            if long_replay:
                meta.update(cycles=plan["pairs"], blocks=plan["blocks"], series=plan["series"],
                            session="long", lock_wake=2 * plan["blocks"], renew_align=plan["blocks"],
                            lead_rise_us=plan["lead_rise"], lead_fall_us=plan["lead_fall"])
            else:
                meta["cycles"] = 4
            manifest["input_replay"] = meta
        data = encoded(manifest)
        (stage / "manifest.json").write_bytes(data)
        launcher = dict(kit=str(dest.relative_to(TOP) if TOP in dest.parents else dest),
                        manifest_sha256=digest(data), touchscreen=1, interactive=True, persistent_data=False,
                        hardware_validation=UNTESTED, limitation="Read-only UFS. Bluetooth inspection only. Wi-Fi and modem off.")
        if live_venus:
            launcher.update(camera_live_venus=True, limitation="Read-only UFS. Photos and movies remain in RAM only.")
        if manifest["interactive_gpu"] or manual:
            (stage / "launcher.json").write_bytes(encoded(launcher))
        stage.rename(dest)
        if not (manifest["interactive_gpu"] or manual):
            print(dest / "manifest.json")
            return
        try:
            check = [sys.executable, A640 / "run-metal.py", "--show", "--candidate", dest / "launcher.json"]
            if live_venus:
                check.append("--camera-live")
            subprocess.run(check, check=True)
        except (OSError, subprocess.CalledProcessError):
            dest.rename(stage)
            raise
    print(dest / "launcher.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="XNU_SRC")
    parser.add_argument("deps", type=Path, help="XNUDEPS")
    parser.add_argument("--out", type=Path, default=INPUT / "a640-interactive-ro-kit")
    parser.add_argument("--staged-root", type=Path, default=INPUT)
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument("--camera-probe", nargs="?", const=1, type=int, default=0, choices=(1, 2, 4),
                         help="select register inspection, sensor ID or one physical frame")
    profile.add_argument("--camera-app", action="store_const", const=5, dest="camera_probe",
                         help="open and test the stock Camera app in a read-only RAM session")
    profile.add_argument("--camera-video", action="store_true",
                         help="record and export a stock Camera clip in a read-only RAM session")
    profile.add_argument("--camera-live", action="store_true", help="manual camera with touch and no timed jobs")
    profile.add_argument("--faceid", action="store_true", help="include the experimental Face ID RAM overlay")
    parser.add_argument("--camera-settle", type=int, help="override PHY settle ticks for the physical frame probe")
    parser.add_argument("--camera-seconds", type=int, help="capture continuously for 1–120 seconds with probe 4")
    parser.add_argument("--camera-sensor", choices=("main", "ultrawide"))
    parser.add_argument("--camera-af", type=int, choices=(0, 1, 2), default=0,
                        help="0 disabled, 1 check Semco EEPROM, 2 calibrated focus in Camera.app")
    options = parser.parse_args()
    try:
        pack(options.xnu, options.deps, options.out.resolve(), options.staged_root,
             faceid=options.faceid, camera_probe=5 if options.camera_video or options.camera_live else options.camera_probe,
             camera_settle=options.camera_settle, camera_seconds=options.camera_seconds,
             camera_video=options.camera_video, camera_sensor=options.camera_sensor, camera_af=options.camera_af,
             manual=options.camera_live)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.error(str(error))
