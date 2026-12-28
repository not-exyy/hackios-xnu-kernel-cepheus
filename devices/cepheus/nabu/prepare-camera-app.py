#!/usr/bin/env python3
"""Stage the stock Camera gesture in a Mi 9 RAM root, or inspect a saved RX2 log offline."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess


# The 24B156 OpenDuet RAM root and the physical S5K3T1 table from the verified
# 2592x1940 capture. Pin the seed files before replacing the camera libraries in
# the RAM root. The System containing /Applications/Camera.app stays read-only.
FILES = {
    "/bin/rwtouch": "d8376fa7b3b834586ecbca72f415d1fa57c2c921f1e7fad4c6b1126b76267881",
    "/lib/libhakios-capture.dylib": "f53f855606cf7e474ff5aada3535c092c9f1191b92cdff8fad9cb0a36ba10eb1",
    "/lib/libhakios-camapp.dylib": "10513284162787d4ff75190eb88e155a4262d84b7b8f83fe4521de2420e3cefa",
    "/fw/camera-s5k3t1.tab": "5455fccd079c3be6a4ae5005f31ad847ba3e7683967aadde67b4d23180663f42",
}
MAIN_VIDEO_HASH = "b12ef303cb57968097fd461e42e5aaf520acee960d147294f316db3c1b26e54d"
REAR_TABLES = {
    "/fw/camera-imx586.tab": "9b74d984564a29603c8e2a38af2363a1519ef40f53dafaa69e20887d04607a05",
    "/fw/camera-imx481.tab": "d2c15e50cc6646f41c57aa6008d757ccb2bbf4608fcf206e782212f611c9f32b",
}
# The physical modes from the pinned RWCTAB02 tables. The stream formats
# used by N104 for Photo and Video are independent of these RAW10 sizes.
SENSORS = {
    "front": dict(chip="S5K3T1", index=0, chip_id="3141", mode=1, width=2592, height=1940, settle=19),
    "main": dict(chip="IMX586", index=1, chip_id="0586", mode=0, width=4000, height=3000, settle=14),
    "ultrawide": dict(chip="IMX481", index=2, chip_id="0481", mode=0, width=4656, height=2608, settle=14),
}
STREAM_PROFILES = {
    None: b"the device made: one stream, the front camera",
    "main": b"the device made: three streams, wide, front and ultra wide",
    "ultrawide": b"the device made: two streams, ultra wide test and front",
}
HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]
REPO = TOP
CAPTURE = "/lib/libhakios-capture.dylib"
CAMAPP = "/lib/libhakios-camapp.dylib"
RESOURCES = b"/hakios/bin/cepheus-ca-resources --audio-hal --ringtones\n"
BASE = RESOURCES + b"/hakios/bin/cepheus-ca-load 135 10 15 &\n"
EXEC = b"exec /sbin/launchd.darwin\n"
# Original OpenDuet Home gestures, then the fourth icon in the row below
# the two widgets (Camera when RX2 advertises camera-rear with cam=5).
# A final Home gesture ends the preview before the host stops the session.
HOME = "flick 0.50 0.99 0.50 0.20 220"
OPEN_CAMERA = f"/hakios/bin/rwtouch wait 119 {HOME} wait 34 {HOME} wait 22 tap 0.84 0.343"
JOB = f"{OPEN_CAMERA} wait 44 {HOME} &"
# Dismiss QuickTake, select the front stream and dismiss the optional location prompt.
CONTINUE_JOB = f"{OPEN_CAMERA} wait 14 tap 0.50 0.536 wait 30 {HOME} &"
SWITCH_CAMERA = f"{OPEN_CAMERA} wait 14 tap 0.50 0.536 wait 19 tap 0.86 0.935"
SWITCH_JOB = f"{SWITCH_CAMERA} wait 21 {HOME} &"
PREVIOUS_FRONT_JOB = f"{SWITCH_CAMERA} wait 8 tap 0.68 0.558 wait 21 {HOME} &"
DIRECT_OPEN = f"/hakios/bin/rwtouch wait 100 {HOME} wait 18 {HOME} wait 13 tap 0.84 0.343"
FRONT_JOB = f"{DIRECT_OPEN} wait 14 tap 0.50 0.536 wait 8 tap 0.68 0.558 wait 24 {HOME} &"
FIRST_VIDEO_JOB = (f"{DIRECT_OPEN} wait 14 tap 0.50 0.536 wait 8 tap 0.68 0.558 "
                   f"wait 9 tap 0.315 0.935 wait 6 tap 0.68 0.558 wait 4 tap 0.50 0.828 "
                   f"wait 6 tap 0.50 0.828 wait 18 {HOME} &")
VIDEO_READY = f"{DIRECT_OPEN} wait 14 tap 0.50 0.536 wait 8 tap 0.68 0.558"
DIRECT_VIDEO_START = f"{VIDEO_READY} wait 17 tap 0.50 0.828"
# Keep recognizing the original photo jobs in archived RX2 logs.
PREVIOUS_REAR_PHOTO_JOB = f"{DIRECT_VIDEO_START} wait 18 {HOME} &"
PREVIOUS_REAR_SWITCH_JOB = (f"{DIRECT_VIDEO_START} wait 6 tap 0.446 0.726 wait 7 tap 0.50 0.828 "
                            "wait 6 tap 0.554 0.726 wait 7 tap 0.50 0.828 &")
# In rear Photo on 24B156 the system location alert is above QuickTake.
# Tap Cancel first, then Continue. Keep the two separate from the shutter.
REAR_FIRST_PHOTO = f"{DIRECT_OPEN} wait 14 tap 0.68 0.558 wait 8 tap 0.50 0.536 wait 12 tap 0.50 0.828"
REAR_PHOTO_JOB = f"{REAR_FIRST_PHOTO} wait 18 {HOME} &"
# Exercise CameraUI's two stock lens buttons in Photo. These coordinates
# are relative to the 414 x 896 N104 layout. Only actual callbacks prove
# whether the tap selected the other sensor. Leave Camera open after
# the last shot. Adding a final Home gesture exceeds rc's 63-word limit.
# A 4224x2376 still took 8.2 seconds. Switching before delivery drops
# the pending picture. Allow time for delivery and for the next preview.
REAR_SWITCH_JOB = (f"{REAR_FIRST_PHOTO} wait 16 tap 0.446 0.726 wait 11 tap 0.50 0.828 "
                   "wait 16 tap 0.554 0.726 wait 11 tap 0.50 0.828 &")
# Open only the latest in-session shot, after the three deliveries.
REAR_REVIEW_JOB = REAR_SWITCH_JOB[:-2] + " wait 10 tap 0.139 0.935 &"
LONG_VIDEO_JOB = f"{DIRECT_VIDEO_START} wait 14 tap 0.50 0.828 wait 60 {HOME} &"
SHORT_VIDEO_JOB = f"{DIRECT_VIDEO_START} wait 5 tap 0.50 0.828 wait 75 {HOME} &"
VIDEO_JOB = f"{DIRECT_VIDEO_START} wait 66 tap 0.50 0.828 wait 24 {HOME} &"
# Use CameraUI's real 0.5x button while still in preview. Avoid changing
# the sensor after the recording has begun.
ULTRA_VIDEO_JOB = (f"{VIDEO_READY} wait 10 tap 0.399 0.726 wait 13 tap 0.50 0.828 "
                   f"wait 16 tap 0.50 0.828 wait 24 {HOME} &")
# Use the same 66 s interval and taps as the 1x endurance run.
ULTRA_SUSTAINED_JOB = ULTRA_VIDEO_JOB.replace("wait 16 tap", "wait 66 tap")
# Use both real selectors in Video, then record on the returned wide port.
MAIN_RETURN_JOB = ULTRA_SUSTAINED_JOB.replace("wait 13 tap 0.50", "wait 6 tap 0.601 0.726 wait 7 tap 0.50")
# Allow cold-start wallpaper activity to settle before the sustained FPS test.
WARM_VIDEO_JOB = f"{VIDEO_READY} wait 57 tap 0.50 0.828 wait 66 tap 0.50 0.828 wait 24 {HOME} &"
CALIBRATION_JOB = f"{DIRECT_VIDEO_START} wait 14 tap 0.50 0.828 wait 24 {HOME} &"
# Two independent rwtouch processes start from /etc/rc. Each line stays
# within rc's argument limit. The second runs only after the rear clips.
def three_movies(seconds):
    if seconds not in (12, 66, 130):
        raise ValueError("Unexpected three-camera recording interval")
    shutter = "tap 0.50 0.828"
    first = (f"{DIRECT_VIDEO_START} wait {seconds} {shutter} wait 10 tap 0.399 0.726 "
             f"wait 14 {shutter} wait {seconds} {shutter} &")
    switch_at = 206 + 2 * seconds
    front = (f"/hakios/bin/rwtouch wait {switch_at} tap 0.86 0.935 wait 14 {shutter} "
             f"wait {seconds} {shutter} wait 12 {HOME} &")
    return first + "\n" + front


TRIO = os.environ.get("CEPHEUS_CAMERA_TRIO", "0")
CALIBRATE = os.environ.get("CEPHEUS_CAMERA_GEOMETRY") == "1"
EXPORT_PATH = "/bin/clip-export"


def _venus21(sensor):
    return sensor == "main" and os.environ.get("CEPHEUS_VENUS_PROBE") == "1" and os.environ.get("CEPHEUS_VENUS_STAGE") == "21"


def _validate_libraries(libraries, sensor, video):
    """Reject mixed Camera.app and cameracaptured profiles before staging the root."""
    if libraries.keys() != {CAPTURE, CAMAPP} or not all(libraries.values()):
        raise ValueError("Expected both Mi 9 Camera libraries")
    capture, app = libraries[CAPTURE], libraries[CAMAPP]
    expect_input = _venus21(sensor) or bool(video and sensor == "main" and os.environ.get("CEPHEUS_VENUS_PROBE") == "1")
    if (b"venus-input: sample=" in capture) != expect_input:
        raise ValueError("Venus input probe does not match the selected camera profile")
    expect_app = expect_input and os.environ.get("CEPHEUS_VENUS_STAGE") == "21"
    if (b"venus-app: configuration=" in capture) != expect_app:
        raise ValueError("Venus compressor does not match the selected camera profile")
    if STREAM_PROFILES[sensor] not in capture:
        raise ValueError(f"The capture library lacks the Mi 9 {sensor or 'front'} profile")
    if video and b"cameracaptured: AVC configuration=" not in capture:
        raise ValueError("The capture library lacks the Mi 9 video pipeline")
    # Each marker comes from the corresponding compile-time branch in
    # inject_camera_app.c. A forced IMX481 profile has no two-lens picker.
    if (b"cepheus registry camera-front=" not in app
            or (b"cepheus stock lens capabilities unavailable" in app) != bool(sensor)
            or (b"cepheus physical ports wide=" in app) != (sensor == "main")
            or (b"cepheus stock video available for ordinary scene connections" in app) != video):
        raise ValueError("Camera.app library does not match the selected Mi 9 lens and launch mode")


def build_libraries(work, video=False, sensor=None, manual=False):
    if sensor not in STREAM_PROFILES:
        raise ValueError(f"Unknown Mi 9 Camera profile {sensor!r}")
    source = REPO / "components/camera/src"
    sdk = TOP / "firmware/tools/theos-sdks/iPhoneOS16.5.sdk"
    clang = [
        "xcrun", "clang", "-arch", "arm64e", "-isysroot", str(sdk), "-mios-version-min=16.0",
        "-DHAKIOS_CEPHEUS_CAMERA", "-dynamiclib",
    ]
    clang.append("-DHAKIOS_CEPHEUS_REAR" if sensor else "-DHAKIOS_CEPHEUS_FRONT_ONLY")
    if sensor == "ultrawide":
        clang.append("-DHAKIOS_CEPHEUS_FORCE_ULTRA")
    targets = {
        CAPTURE: (
            ["-O2", "-DHAKIOS_IOS27", "-framework", "CoreFoundation", "-framework", "CoreMedia",
             "-framework", "CoreVideo", "-framework", "IOSurface", "-lobjc"],
            ("inject_capture.c", "camera_device.c", "camera_isp.c"),
        ),
        CAMAPP: (["-O1", "-framework", "CoreFoundation", "-framework", "IOKit", "-lobjc"],
                 ("inject_camera_app.c", Path(__file__).resolve().with_name("camera-clip-handoff.c"))),
    }
    if _venus21(sensor) or (video and sensor == "main" and os.environ.get("CEPHEUS_VENUS_PROBE") == "1"):
        options, sources = targets[CAPTURE]
        options.extend(["-DHAKIOS_CEPHEUS_VENUS_INPUT", "-I", str(HERE)])
        sources += (HERE / "venus-hfi.c",)
        if os.environ.get("CEPHEUS_VENUS_STAGE") == "21":
            options.append("-DHAKIOS_CEPHEUS_VENUS_APP")
            sources += (HERE / "venus-avcc.c",)
        targets[CAPTURE] = (options, sources)
    if TRIO != "0":
        if not (_venus21(sensor) and video and not manual and TRIO in ("12", "66", "130")):
            raise ValueError("Three movies require automated Venus stage 21")
        targets[CAMAPP][0].append("-DCEPHEUS_TRIO")
    if manual and (sensor != "main" or video):
        raise ValueError("Manual camera requires main without a launch shortcut")
    if sensor == "main" and not video:
        # Keep the exact manual capture pipeline in the rear photo test.
        # Only the video scenario forces Camera to open in Video mode.
        targets[CAPTURE][0].append("-DHAKIOS_CEPHEUS_VIDEO")
    if sensor == "main":
        avc = os.environ.get("CEPHEUS_CAMERA_AVC", "auto") if video or _venus21(sensor) else "auto"
        if avc not in ("auto", "0", "1", "split"):
            raise ValueError("Rear AVC expects auto, 0, 1 or split")
        if avc == "auto":
            targets[CAPTURE][0].append("-DHAKIOS_CEPHEUS_AVC_AUTO")
        elif avc == "1":
            targets[CAPTURE][0].append("-DHAKIOS_CEPHEUS_AVC_USAGE1")
        elif avc == "split":
            targets[CAPTURE][0].append("-DHAKIOS_CEPHEUS_LIMIT_RENDER")
    if (video or _venus21(sensor)) and sensor == "main" and os.environ.get("CEPHEUS_CAMERA_CLOCK") == "1":
        targets[CAPTURE][0].append("-DHAKIOS_CEPHEUS_MOVIE_CLOCK")
    if video:
        clang.append("-DHAKIOS_CEPHEUS_VIDEO")
        if CALIBRATE:
            clang.append("-DHAKIOS_CEPHEUS_GEOMETRY")
    libraries = {}
    for path, (options, sources) in targets.items():
        name = Path(path).name
        linked, binary = work / (name + ".linked"), work / name
        subprocess.run(clang + options + ["-install_name", "/hakios" + path, "-o", linked]
                       + [source / file for file in sources], check=True)
        subprocess.run([REPO / "arch/arm64/tools/pacstrip", "macho", linked, binary],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["codesign", "--force", "--sign", "-", "--timestamp=none", binary], check=True)
        subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
        libraries[path] = binary.read_bytes()
    _validate_libraries(libraries, sensor, video)
    return libraries


def build_exporter(work):
    sdk = TOP / "firmware/tools/theos-sdks/iPhoneOS16.5.sdk"
    linked, binary = work / "clip-export.linked", work / "clip-export"
    options = ["-DCEPHEUS_FAST_EXPORT"] if os.environ.get("CEPHEUS_CAMERA_FAST_EXPORT") == "1" else []
    if TRIO != "0":
        options.append("-DCEPHEUS_TRIO=" + TRIO)
    subprocess.run(["xcrun", "clang", "-arch", "arm64e", "-isysroot", str(sdk),
                    "-mios-version-min=16.0", "-O2", "-o", linked,
                    *options, Path(__file__).with_name("camera-clip-export.c"), "-lz"], check=True)
    subprocess.run([REPO / "arch/arm64/tools/pacstrip", "macho", linked, binary],
                   check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["codesign", "--force", "--sign", "-", "--timestamp=none", binary], check=True)
    subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
    return binary.read_bytes()


def apply(entries, libraries=None, exporter=None, sensor=None, main_video=False):
    """Apply after pack-kit strips the old rwtouch line and installs the sensor tables."""
    if sensor not in STREAM_PROFILES or (sensor and not libraries):
        raise ValueError("Expected a supported Camera profile and its libraries")
    if libraries is not None:
        _validate_libraries(libraries, sensor, exporter is not None)
    files = {**FILES, **REAR_TABLES} if sensor else FILES
    if main_video:
        if sensor != "main" or not exporter:
            raise ValueError("16:9 RAW requires a rear video test")
        files["/fw/camera-imx586.tab"] = MAIN_VIDEO_HASH
    for path, digest in files.items():
        file = entries.get(path)
        if not file or not file.data or sha256(file.data).hexdigest() != digest:
            raise ValueError(f"Unexpected Camera profile input {path}")
    rules = entries["/etc/inject.conf"].data.splitlines()
    for line in (b"/hakios/lib/libhakios-capture.dylib cameracaptured",
                 b"/hakios/lib/libhakios-camapp.dylib Camera"):
        if rules.count(line) != 1:
            raise ValueError("Unexpected 24B156 Camera library assignment")
    rc = entries["/etc/rc"]
    if rc.data != BASE + EXEC:
        raise ValueError("Expected the passive RAM root before adding Camera gestures")
    job = VIDEO_JOB if exporter is not None else FRONT_JOB if libraries is not None else JOB
    if sensor and exporter is None:
        job = REAR_PHOTO_JOB
    if os.environ.get("CEPHEUS_CAMERA_SWITCH") == "1":
        if sensor != "main" or exporter is not None:
            raise ValueError("CEPHEUS_CAMERA_SWITCH=1 requires the main rear Camera photo profile")
        job = REAR_SWITCH_JOB
    if os.environ.get("CEPHEUS_CAMERA_REVIEW") == "1":
        if job != REAR_SWITCH_JOB:
            raise ValueError("Latest photo review requires the rear lens switch test")
        job = REAR_REVIEW_JOB
    prefix = b""
    if exporter is not None:
        if not exporter or not libraries or EXPORT_PATH in entries:
            raise ValueError("Expected a fresh movie exporter and Camera libraries")
        if CALIBRATE:
            job = CALIBRATION_JOB
        elif os.environ.get("CEPHEUS_CAMERA_WARMUP") == "1":
            job = WARM_VIDEO_JOB
        entries[EXPORT_PATH] = rc._replace(mode=0o100755, data=exporter)
        prefix = b"/hakios/bin/clip-export &\n"
    if os.environ.get("CEPHEUS_CAMERA_VIDEO_ULTRA") == "1":
        if sensor != "main" or exporter is None or job != VIDEO_JOB:
            raise ValueError("0.5x video needs the three-port rear video profile")
        job = ULTRA_SUSTAINED_JOB if os.environ.get("CEPHEUS_CAMERA_LONG") == "1" else ULTRA_VIDEO_JOB
    if os.environ.get("CEPHEUS_CAMERA_VIDEO_RETURN") == "1":
        if sensor != "main" or exporter is None or job != VIDEO_JOB:
            raise ValueError("Rear video return requires the automatic three-port video profile")
        job = MAIN_RETURN_JOB
    if TRIO != "0":
        if job != VIDEO_JOB or not _venus21(sensor):
            raise ValueError("Three movies cannot be combined with a different Camera scenario")
        job = three_movies(int(TRIO))
    if any(len(line.split()) > 63 for line in job.splitlines()):
        raise ValueError("Camera gesture exceeds the 63-word /etc/rc limit")
    startup = (RESOURCES if exporter is not None else BASE) + prefix + job.encode() + b"\n" + EXEC
    entries["/etc/rc"] = rc._replace(data=startup)
    lens = sensor or "front"
    report = {"job": job, "rc_sha256": sha256(startup).hexdigest(), "input_sha256": dict(files),
              "sensor": f"{lens} {SENSORS[lens]['chip']}", "client": "/Applications/Camera.app/Camera",
              "scenario": "video" if exporter is not None else "direct-preview" if libraries is not None else "legacy"}
    if sensor:
        report["physical_sensor"] = dict(sensor_profiles(main_video)[sensor])
        report["photo_shutter"] = job in (REAR_PHOTO_JOB, REAR_SWITCH_JOB, REAR_REVIEW_JOB)
        report["lens_switch"] = job in (REAR_SWITCH_JOB, REAR_REVIEW_JOB)
        if exporter is not None:
            if sensor == "main":
                report["rear_avc"] = os.environ.get("CEPHEUS_CAMERA_AVC", "auto")
            report["recording_sensor"] = "ultrawide" if job in (ULTRA_VIDEO_JOB, ULTRA_SUSTAINED_JOB) else sensor
    if TRIO != "0":
        report.pop("recording_sensor", None)
        report.update(movie_seconds=int(TRIO), movie_sensors=["main", "ultrawide", "front"])
    if exporter is not None:
        report["exporter_sha256"] = sha256(exporter).hexdigest()
    if libraries is not None:
        for path, data in libraries.items():
            entries[path] = entries[path]._replace(data=data)
        report["preview_mirrored"] = sensor is None
        report["library_sha256"] = {path: sha256(data).hexdigest() for path, data in libraries.items()}
    return report


def sensor_profiles(main_video=False):
    if not main_video:
        return SENSORS
    return dict(SENSORS, main=dict(SENSORS["main"], height=2250))


def sessions(log, sensor=None, main_video=False):
    """Keep cam=5 source, read milestones and teardown tied to one session ID."""
    profiles = sensor_profiles(main_video)
    if sensor is not None and sensor not in profiles:
        raise ValueError(f"Unknown Mi 9 camera {sensor!r}")
    records = {}
    # Console writes from a process can precede a complete kernel record on the same line.
    for sid, event in re.findall(r"camera: session (\d+) ([^\r\n]+)", log):
        row = records.setdefault(int(sid), {"id": int(sid), "start": None, "reads": [], "end": None})
        start = re.fullmatch(r"start source=(\w+) sensor=(\w+) mode=(\d+) size=(\d+)x(\d+) settle=(\d+)", event)
        read = re.fullmatch(r"client=(\S+) pid=(\d+) full=(\d+) client_full=(\d+) seq=(\d+) "
                            r"bytes=(\d+) elapsed_ms=(\d+)", event)
        end = re.fullmatch(r"ended \(([^)]+)\) elapsed_ms=(\d+) done=(\d+) last_seq=(\d+) full=(\d+) "
                           r"partial=(\d+) errors=(\d+) late=(\d+) odd=(\d+) idle=([01])", event)
        if start:
            row["start"] = dict(source=start[1], sensor=start[2], mode=int(start[3]), width=int(start[4]),
                                height=int(start[5]), settle=int(start[6]))
        elif read:
            fields = ("pid", "full", "client_full", "seq", "bytes", "elapsed_ms")
            row["reads"].append(dict(zip(fields, map(int, read.groups()[1:])), client=read[1]))
        elif end:
            fields = ("elapsed_ms", "done", "last_seq", "full", "partial", "errors", "late", "odd")
            row["end"] = dict(zip(fields, map(int, end.groups()[1:-1])), reason=end[1], idle=end[10] == "1")
    for row in records.values():
        # A rolling log can lose its start. Never borrow the source from a different session.
        row["lens"] = next((name for name, spec in profiles.items() if row["start"] == dict(
            source="sensor", sensor=spec["chip"], mode=spec["mode"], width=spec["width"],
            height=spec["height"], settle=spec["settle"])), None)
        row["physical"] = row["lens"] is not None and sensor in (None, row["lens"])
        frame_bytes = None
        if row["lens"]:
            mode = profiles[row["lens"]]
            stride = (mode["width"] * 10 // 8 + 15) & ~15  # RAW10_STRIDE in drivers/board/camera.c
            frame_bytes = stride * mode["height"]
        # Only the first full read and every sixtieth per client are logged.
        # The close counter covers all clients. "last_seq" is a sensor sequence.
        row["cameracaptured_full_min"] = max(
            (r["client_full"] for r in row["reads"] if r["client"] == "cameracaptured"
             and r["pid"] > 0 and r["bytes"] == frame_bytes and 0 < r["client_full"] <= r["full"] <= r["seq"]),
            default=0)
        end = row["end"]
        row["closed_idle"] = bool(end and end["reason"] == "closed" and end["idle"])
    return list(records.values())


def evidence(log, sensor=None, main_video=False):
    """Report one capture window. Never count overlapping RX2 snapshots twice.

    Camera can be prewarmed by SpringBoard. A process launch alone does not
    establish a running graph, and callback delivery alone cannot prove what
    was drawn. Check the corresponding screen captures for the live preview.
    """
    def present(pattern):
        return bool(re.search("^" + pattern, log, re.M))

    streams = re.findall(r"^hakios: camera: stream: stop \((\d+) frames, (\d+) pictures given\)", log, re.M)
    stops = re.findall(r"^camera: the frames for Darwin stopped \(([^)]+)\): (\d+) done, "
                       r"(\d+) given, (\d+) written over", log, re.M)
    outputs = re.findall(r"^hakios: camera: ((?:Primary|Secondary)Scaler): the first picture given "
                         r"\((\d+)x(\d+) (....)\)", log, re.M)
    isp_inputs = re.findall(r"^hakios: camera: cepheus: (Front Camera|Back Camera|Back Ultra Wide Camera) chip=(\S+) "
                            r"sensor=(\d+) raw=(\d+)x(\d+) turned=([01]) format=\d+ "
                            r"asked=(\d+\.\d+) base=(\d+\.\d+) zoom=(\d+\.\d+)", log, re.M)
    geometry = re.findall(r"^hakios: Camera: cepheus preview ([\d.]+)x([\d.]+) y=(-?[\d.]+) "
                          r"port=([\d.]+)x([\d.]+) picture=(-?[\d.]+),(-?[\d.]+) ([\d.]+)x([\d.]+)", log, re.M)
    observed = sessions(log, sensor, main_video)
    spec_by_lens = sensor_profiles(main_video)
    expected = spec_by_lens if sensor is None else {sensor: spec_by_lens[sensor]}
    chip_ids = [name for name, spec in SENSORS.items() if present(
        re.escape(f"camera: the {name} ({spec['chip']}) sensor's chip ID: 0x{spec['chip_id']} (as Android expects)"))]
    profiles = [name or "front" for name, marker in STREAM_PROFILES.items()
                if present("hakios: camera: " + re.escape(marker.decode()))]
    positions = [int(v) for v in re.findall(
        r"hakios: Camera: cepheus scene shortcut_reads=\d+ preview_position=(-?\d+)", log)]
    # This marker is emitted only after the actual StillImage handler returns.
    # It does not assert that a file has been encoded or saved in Photos.
    stills = [
        dict(chip=chip, sensor=int(index), sequence=int(seq), width=int(w), height=int(h), zoom=float(zoom))
        for chip, index, seq, w, h, zoom in re.findall(
            r"^hakios: camera: cepheus: still delivered chip=(\w+) sensor=(\d+) seq=(\d+) "
            r"output=(\d+)x(\d+) zoom=(\d+\.\d+)", log, re.M)
    ]
    # Keep the native sensor indices, not the N104 device numbers. A
    # change of digital zoom on one camera cannot satisfy this check.
    photo_lenses = [next((name for name, spec in SENSORS.items()
                          if frame["chip"] == spec["chip"] and frame["sensor"] == spec["index"]
                          and frame["sequence"] > 0 and frame["zoom"] == 1), None) for frame in stills]
    focus_ranges = []
    for chip, *values in re.findall(
            r"^hakios: camera: cepheus: focus chip=(\w+) sensor=(\d+) samples=(\d+) changes=(\d+) "
            r"first=(-?\d+) last=(-?\d+) min=(-?\d+) max=(-?\d+)", log, re.M):
        fields = ("sensor", "samples", "changes", "first", "last", "min", "max")
        focus_ranges.append(dict(zip(fields, map(int, values)), chip=chip))
    return {
        "expected_sensor": sensor,
        "job_started": any(present(re.escape("$ " + job)) for job in (
            JOB, CONTINUE_JOB, SWITCH_JOB, PREVIOUS_FRONT_JOB, FRONT_JOB, REAR_PHOTO_JOB, REAR_SWITCH_JOB, REAR_REVIEW_JOB,
            PREVIOUS_REAR_PHOTO_JOB, PREVIOUS_REAR_SWITCH_JOB,
            FIRST_VIDEO_JOB, LONG_VIDEO_JOB, SHORT_VIDEO_JOB, CALIBRATION_JOB, VIDEO_JOB, WARM_VIDEO_JOB, ULTRA_VIDEO_JOB, ULTRA_SUSTAINED_JOB, MAIN_RETURN_JOB,
            three_movies(12).splitlines()[0], three_movies(66).splitlines()[0], three_movies(130).splitlines()[0])),
        "camera_exec": present(r"exec: Camera gets DYLD_INSERT_LIBRARIES=.*libhakios-camapp\.dylib"),
        "camera_layer": present(r"hakios: Camera: the preview's (?:picture layer|sublayer) "),
        "daemon_bridge": present(r"hakios: cameracaptured: the camera is the kernel's \(/dev/hakios-camera\)"),
        "capture_profiles": profiles,
        "front_stream_registered": bool(profiles),
        "rear_stream_registered": any(p in profiles for p in ("main", "ultrawide")),
        "physical_ports": [
            dict(wide=wide == "1", ultra=ultra == "1", lens_picker=picker == "1")
            for wide, ultra, picker in re.findall(
                r"^hakios: Camera: cepheus physical ports wide=([01]) ultra=([01]) lens_picker=([01])", log, re.M)
        ],
        "focus_ranges": focus_ranges,
        "photo_requested": present("hakios: camera: stream: a photograph asked for StillImageCaptureNow"),
        "photo_deliveries": stills,
        "photo_round_trip": any(photo_lenses[i:i+3] == ["main", "ultrawide", "main"]
                                for i in range(len(photo_lenses) - 2)),
        "photo_delivered": any(frame["chip"] == spec["chip"] and frame["sensor"] == spec["index"]
                               for frame in stills for spec in expected.values()),
        "selfie_scene": present(r"hakios: Camera: cepheus scene shortcut=com\.apple\.camera\.shortcuts\.selfie"),
        "video_scene": present(r"hakios: Camera: cepheus scene shortcut=com\.apple\.camera\.shortcuts\.video"),
        "preview_position": positions,
        "selfie_position": positions,
        "movie_started": present(r"hakios: Camera: movie started"),
        "movie_finished_errors": [int(v) for v in re.findall(
            r"hakios: Camera: movie finished error=(-?\d+)", log)],
        "movie_source": [
            {"width": int(w), "height": int(h), "rotation": rotation}
            for w, h, rotation in re.findall(
                r"hakios: Camera: movie source (\d+)x(\d+) rotation=(stock90|corrected|upright)", log)
        ],
        "movie_handoff": [
            {"result": result, "bytes": int(size), "errno": int(error)}
            for result, size, error in re.findall(
                r"hakios: Camera: movie handoff result=(\S+) bytes=(\d+) errno=(\d+)", log)
        ],
        "movie_sink_frames": max((int(v) for v in re.findall(
            r"hakios: cameracaptured: movie sink video=(\d+)", log)), default=0),
        "front_capability_published": present(r"camera: cepheus capability camera-front=1 (?:published|camera-rear=1)"),
        "rear_capability_published": present(r"camera: cepheus capability camera-front=1 camera-rear=1"),
        "registry_facing": [
            {"front": int(front), "rear": int(rear)}
            for front, rear in re.findall(
                r"^hakios: Camera: cepheus registry camera-front=(-?\d+) camera-rear=(-?\d+)", log, re.M)
        ],
        "device_preferences": [
            {"original": int(original), "type": kind, "default": int(default)}
            for original, kind, default in re.findall(
                r"^hakios: Camera: cepheus CAMUserPreferenceCaptureDevice original=(-?\d+) "
                r"type=(\w+) default=(-?\d+)", log, re.M)
        ],
        "isp_inputs": [
            {"device": name, "chip": chip, "sensor": int(index), "width": int(w), "height": int(h),
             "rotated_180": turned == "1", "asked_zoom": float(asked), "base_zoom": float(base),
             "applied_zoom": float(zoom)}
            for name, chip, index, w, h, turned, asked, base, zoom in isp_inputs
        ],
        "preview_rotation_degrees": [int(angle) for angle in re.findall(
            r"^hakios: cameracaptured: the Preview Scaler turns the camera's buffer by (\d+) degrees", log, re.M)],
        "preview_geometry": [
            {"container": [float(w), float(h)], "container_top": float(y), "port": [float(sw), float(sh)],
             "picture": [float(px), float(py), float(pw), float(ph)]}
            for w, h, y, sw, sh, px, py, pw, ph in geometry
        ],
        "sensor_id": any(name in expected for name in chip_ids),
        "verified_sensor_ids": chip_ids,
        "physical_start": any(s["physical"] for s in observed),
        "physical_daemon_read": any(s["physical"] and s["cameracaptured_full_min"] > 0 for s in observed),
        "sessions": observed,
        "loader_stops": [{"drained": ok == "1", "wait_ms": int(ms)} for ok, ms in re.findall(
            r"^camera: loader stop drained=([01]) wait_ms=(\d+)\r?$", log, re.M)],
        "kernel_header": any(present(f"hakios: camera: frames of {s['width']}x{s['height']} from the kernel ")
                             for s in expected.values()),
        "graph_started": present(r"hakios: camera: stream: the graph starts the stream "),
        "first_pictures": [{"output": o, "width": int(w), "height": int(h), "format": f}
                           for o, w, h, f in outputs],
        "read_windows_fps": [float(x) for x in re.findall(
            r"^hakios: camera: timing: 60 frames in [0-9.]+ s \(([0-9.]+) a second\)", log, re.M)],
        "graph_stops": [{"frames_read": int(n), "primary_delivered": int(m)} for n, m in streams],
        "kernel_stops": [{"reason": why, "done": int(n), "last_seq": int(m), "written_over": int(k)}
                         for why, n, m, k in stops],
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sensor", choices=SENSORS, help="only count evidence for this physical camera")
    parser.add_argument("logs", nargs="+", type=Path, help="kernel.log from a saved live capture")
    args = parser.parse_args()
    print(json.dumps({str(p): evidence(p.read_text(errors="replace"), args.sensor) for p in args.logs}, indent=2))
