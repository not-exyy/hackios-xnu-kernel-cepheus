#!/usr/bin/env python3
"""Boot a finite Mi 9 camera RAM diagnostic and verify exported CSI frames."""
import argparse
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess
import sys
import tempfile
import time

CEPHEUS = Path(__file__).resolve().parents[1]
proofs = runpy.run_path(str(CEPHEUS / "a640/result.py"))
require = proofs["require"]
SECONDS = 105


RAW = {
    # chip, width, height, Bayer phase in the RWCAM001 header, phase name
    "front": ("S5K3T1", 2592, 1940, 1, "GRBG"),
    "main": ("IMX586", 4000, 3000, 0, "RGGB"),
    "ultrawide": ("IMX481", 4656, 2608, 0, "RGGB"),
}


def frame_payload(data, count, selected="front"):
    require(len(data) >= 4096, "Truncated camera recording")
    fields = struct.unpack_from("<8s8I16sI", data)
    magic, width, height, stride, fmt, bayer, recorded, size, source, sensor, slot = fields
    chip, w, h, phase, _ = RAW[selected]
    require(magic == b"RWCAM001" and (width, height) == (w, h) and
            stride == ((w * 10 // 8 + 15) & ~15) and fmt == source == 1 and bayer == phase and recorded == count and
            size == stride * height and slot == count - 1 and
            sensor == chip.encode().ljust(16, b"\0"), f"Unexpected {chip} frame header")
    require(len(data) == ((4096 + 2 * size + 16383) // 16384) * 16384,
            "Unexpected camera DMA allocation size")
    frames = [data[4096 + i * size:4096 + (i + 1) * size] for i in range(count)]
    require(all(any(pixels) for pixels in frames), "A recorded DMA buffer remained zero")
    return frames


def csi_frame(log, sustained=False, selected="front"):
    _, width, height, _, _ = RAW[selected]
    expected = width * height * 10 // 8
    final_bytes = expected if sustained else 0
    stream = re.search(r"^camera: after the frames: CSID rx irq \S+, packets (\d+), "
                       rf"ecc (\d+), crc (\d+); RDI0 irq \S+ status \S+, bytes (\d+)/{final_bytes}; "
                       r"IFE irq \S+ \S+, violation (\d+); bus irq .*?, comp error (\d+);", log, re.M)
    require(stream, "Missing CSI receive and IFE completion counts")
    packets, ecc, crc, wire_bytes, violations, comp = map(int, stream.groups())
    require(packets >= height and wire_bytes == expected and ecc == crc == violations == comp == 0,
            "CSI or IFE evidence does not describe the complete sensor frame")
    return dict(csi_packets=packets, wire_bytes=wire_bytes, csi_ecc_errors=ecc, csi_crc_errors=crc,
                ife_violations=violations, ife_completion_errors=comp)


def driver_frame(data, log, selected="front"):
    _, width, height, _, bayer = RAW[selected]
    pixels, = frame_payload(data, 1, selected)
    written = re.search(r"^camera: frame 1 written, (\d+) ms after the sensor was started$", log, re.M)
    sample = re.search(r"^camera: the frame's first bytes: ((?:[0-9a-f]{2} ){9}[0-9a-f]{2}) \.\.\. \(frames done: 1\)$",
                       log, re.M)
    require(written and sample and bytes.fromhex(sample[1]) == pixels[:10],
            "Frame is not tied to the kernel's DMA completion and readback")
    return dict(width=width, height=height, stride=(width * 10 // 8 + 15) & ~15, format="MIPI RAW10",
                bayer=bayer, physical_frames=1, latency_ms=int(written[1]), **csi_frame(log, selected=selected),
                recording=proofs["record"](data), pixels=proofs["record"](pixels))


def driver_stream(data, log, requested):
    frames = frame_payload(data, 2)
    summary = re.search(r"^camera: sustained result=ok seconds=(\d+) done=(\d+) sof=(\d+) "
                        r"first_us=(\d+) last_us=(\d+) elapsed_us=(\d+) fps_milli=(\d+) "
                        r"max_gap_us=(\d+) bad_size=0$", log, re.M)
    require(summary, "Missing successful sustained CSI capture")
    seconds, done, sof, first, last, elapsed, fps, gap = map(int, summary.groups())
    require(seconds == requested and 2 <= done <= 4097 and sof == done and elapsed == last - first
            and elapsed >= requested * 1_000_000 and 0 < gap < 1_500_000
            and fps == (done - 1) * 1_000_000_000 // elapsed, "Inconsistent continuous CSI timing")
    offset = 4096 + sum(map(len, frames))
    magic, entries, quantum = struct.unpack_from("<8sII", data, offset)
    require(magic == b"RWTIME01" and entries == done and quantum == 32
            and offset + 16 + 2 * (done - 1) <= len(data), "Missing per-frame CSI timing table")
    intervals = struct.unpack_from(f"<{done - 1}H", data, offset + 16)
    require(all(intervals) and sum(intervals) == elapsed // quantum
            and abs(max(intervals) * quantum - gap) < quantum, "Frame intervals disagree with capture timing")
    require(frames[0] != frames[1], "The first and last sensor samples are identical")
    saved = []
    for slot, (index, pixels) in enumerate(zip((1, done), frames)):
        sample = re.search(rf"^camera: sustained sample slot={slot} frame={index} first=([0-9a-f]{{20}})$",
                           log, re.M)
        require(sample and bytes.fromhex(sample[1]) == pixels[:10],
                f"Sample {index} did not match DMA readback")
        saved.append(dict(frame=index, pixels=proofs["record"](pixels)))
    return dict(width=2592, height=1940, stride=3248, format="MIPI RAW10", bayer="GRBG",
                requested_seconds=requested, elapsed_us=elapsed, physical_frames=done, start_of_frame_events=sof,
                fps_milli=fps, max_gap_us=gap, **csi_frame(log, sustained=True), sample_frames=saved,
                recording=proofs["record"](data))


def validate(kit):
    manifest = json.loads((kit / "manifest.json").read_bytes())
    kind = manifest.get("camera_probe")
    level = {"sensor-id": 2, "sensor-frame": 4, "sensor-stream": 4}.get(kind)
    args = (kit / "bootargs.txt").read_text().split()
    unique = {w.partition("=")[0]: w for w in args}
    wanted = {"ufs_write=0", "ufs=2", "ufs_native=0", "root_apfs=ufs_darwin",
              "gpu=0"}
    blocked = {"cam_fake", "cam_pattern", "a640_replay", "loader_return_after", "return_panic",
               "cam_mode", "cam_sensor"}
    duration = manifest.get("camera_capture_seconds")
    app = kind == "camera-app"
    scenario = manifest.get("camera_app_scenario")
    if app:
        level = 5
        wanted.update(("metal=1", "adreno_native=7", "metal_procs=backboardd,cameracaptured",
                       "gpu_lease_renew=1"))
        if manifest.get("physical_touch") is False:
            wanted.add("touchscreen=0")
            blocked.update(("a640_interactive", "a640_touch_boost"))
            require(not any(key.startswith("ftm5_") for key in unique), "Physical touch arguments in app test")
        else:
            wanted.update(("touchscreen=1", "a640_interactive=1"))
        if manifest.get("physical_buttons") is False:
            wanted.add("buttons=0")
            blocked.add("button_actions")
        require(scenario in (None, "direct-preview", "video"), "Unknown Camera runtime scenario")
        if scenario == "video":
            require(manifest.get("physical_touch") is False and manifest.get("physical_buttons") is False,
                    "Movie capture requires automated input")
            mic = manifest.get("camera_mic", 0)
            require(type(mic) is int and (mic == 0 or (mic in (2, 3, 4) and manifest.get("venus_stage") == 21
                    and b"mic: Tavil" in (kit / "kernel.macho").read_bytes())), "Invalid camera microphone")
            wanted.update((f"mic={mic}", "adsp=1", "sound=4"))
            if mic == 3:
                wanted.add("mic_secs=5")
            else:
                blocked.add("mic_secs")
        blocked.add("cam_settle")
    else:
        wanted.update(("metal=0", "adsp=0", "sound=0"))
        blocked.update(("adreno_native", "a640_interactive", "gpu_lease_renew"))
    if app and manifest.get("camera_front_capability") is True:
        wanted.add("cam_front=1")
    else:
        blocked.add("cam_front")
    sensor = manifest.get("camera_sensor")
    blocked.update(("cam_rear", "cam_keep_mb", "cam_rear_af"))
    if "venus_probe" in manifest:
        require(manifest["venus_probe"] is True and app and sensor == "main"
                and manifest.get("physical_touch") is False and manifest.get("physical_buttons") is False,
                "Unexpected Venus diagnostic profile")
        wanted.add("venus_probe=1")
    else:
        blocked.add("venus_probe")
    if "venus_stage" in manifest:
        stage = manifest["venus_stage"]
        require(type(stage) is int and stage in (1, 2, 3, 4, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21) and manifest.get("venus_probe") is True
                and scenario == ("video" if stage == 21 else "direct-preview"), "Unexpected Venus stage or camera mode")
        if stage in (17, 18, 19, 20):
            require(manifest.get("venus_sensor") == ("IMX481" if stage <= 18 else "S5K3T1"),
                    "Unexpected physical camera for private Venus recording")
        if stage in (15, 16, 17, 18, 19, 20):
            require(sensor == "main" and manifest["camera_probe"] == "camera-app"
                    and not manifest.get("camera_af"), "Expected the private camera capture profile")
        if stage >= 2:
            loader_hash = manifest["openduet"]["sha256"]["boot_image"]
            require(loader_hash == "36ecbd81d81ae179eac36538ee026f5d88822dfb1a8ac26df4747a882bc5f179"
                    or (stage <= 16 and loader_hash == "0edc17bf75b8eae161fddc2e278c6978a7a72eb060a52e0e52572f928bc99add")
                    or (stage < 15 and loader_hash == "88733432342f53bd0420112004ae6b3a9c999733950717eb14c6d16305529507"),
                    "Expected RAM loader with verified PIL reservation")
        wanted.add(f"venus_stage={stage}")
    else:
        blocked.add("venus_stage")
    if "venus_early" in manifest:
        require(manifest["venus_early"] is True and manifest.get("venus_stage") == 16,
                "Unexpected early capture profile")
        wanted.add("cam_after=9")
    else:
        blocked.add("cam_after")
    if manifest.get("camera_clock"):
        require(manifest["camera_clock"] is True and app and sensor == "main"
                and (scenario == "video" or (scenario == "direct-preview" and manifest.get("venus_stage") in (15, 16, 17, 18, 19, 20)))
                and manifest.get("physical_touch") is False and manifest.get("physical_buttons") is False,
                "CPU camera test requires the automatic rear movie profile")
        wanted.update(("cam_clock=1", "thermal=2", "cpufreq=0", "ddr=0"))
        blocked.update(("osm_ui", "osm_test", "osm_ro", "a640_touch_boost"))
    else:
        blocked.add("cam_clock")
    focus = manifest.get("camera_af", 0)
    if focus:
        require(type(focus) is int and sensor and (focus == 1 or (app and focus == 2)),
                "Invalid rear lens control mode")
        blocked.remove("cam_rear_af")
        wanted.add(f"cam_rear_af={focus}")
    if sensor is not None:
        require(sensor in ("main", "ultrawide") and kind in ("sensor-id", "sensor-frame", "camera-app"),
                "Invalid physical rear camera profile")
        blocked.remove("cam_sensor")
        blocked.add("cam_settle")
        wanted.add(f"cam_sensor={sensor}")
        if level == 4:
            blocked.remove("cam_keep_mb")
            wanted.add("cam_keep_mb=32")
        if app:
            blocked.remove("cam_rear")
            wanted.add("cam_rear=1")
    wanted.add(f"cam={level}")
    if kind == "sensor-stream":
        require(type(duration) is int and 1 <= duration <= 120
                and unique.get("cam_seconds") == f"cam_seconds={duration}", "Invalid sustained capture duration")
        blocked.update(("cam_frames", "cam_settle"))
    else:
        require(duration is None, "Frame and ID probes do not carry a capture duration")
        blocked.add("cam_seconds")
    if kind == "sensor-frame":
        wanted.add("cam_frames=1")
    else:
        blocked.add("cam_frames")
    require(level and len(unique) == len(args) and wanted <= set(args) and not blocked & unique.keys()
            and manifest.get("stage") == ("camera-app" if app else "camera")
            and manifest.get("continuous_session") is app
            and manifest.get("storage_write") is None and manifest.get("interactive_gpu") is False
            and manifest.get("automatic_ui_input") is app and "input_replay" not in manifest
            and not manifest.get("experimental_faceid") and " ".join(args) == manifest["bootargs"],
            "Expected a read-only physical camera profile with matching boot arguments")
    for section in ("files", "native_sources"):
        for name, row in manifest[section].items():
            file = (kit / name).resolve(strict=True)
            require(kit in file.parents, "Kit artifact outside the kit")
            proofs["checked"](file, row)
    require(manifest["openduet"]["storage"] == "read-only" and manifest["openduet"]["ram_load_only"] is True and
            manifest["openduet"]["sha256"]["boot_image"] == manifest["files"]["cepheus-ufs-loader.img"]["sha256"],
            "Camera run requires the pinned read-only OpenDuet loader")
    if "venus_probe" in manifest:
        layout = json.loads((kit / "bt-root.json").read_bytes())
        hashes = runpy.run_path(str(CEPHEUS / "nabu/venus-firmware.py"))["HASHES"]
        require(layout.get("venus_firmware") == hashes, "Unexpected Venus firmware")
    if "camera_main_video" in manifest:
        require(manifest["camera_main_video"] is True and app and scenario == "video" and sensor == "main",
                "The 16:9 sensor mode requires the automatic rear movie profile")
        layout = json.loads((kit / "bt-root.json").read_bytes())
        api = runpy.run_path(str(CEPHEUS / "nabu/prepare-camera-app.py"))
        require(layout["rear_tables"].get("/fw/camera-imx586.tab") == api["MAIN_VIDEO_HASH"]
                and layout["camera_test"]["physical_sensor"] == api["sensor_profiles"](True)["main"],
                "Unexpected IMX586 video mode or table")
    return manifest, level


def fastboot(*args, out, timeout=9):
    call = subprocess.run(["fastboot", "-s", "xnuloader", *args], capture_output=True, timeout=timeout)
    text = (call.stdout + call.stderr).decode(errors="replace")
    with (out / "camera-transport.log").open("a") as log:
        log.write(text)
    require(not call.returncode and "FAILED" not in text, text.strip())
    return text


def movie_snapshot(path, out, *, attempts=4):
    # A failed USB read can leave a truncated snapshot. Re-stage the log
    # before retrying and keep previously validated rows from other passes.
    for attempt in range(attempts):
        try:
            fastboot("oem", "log", out=out)
            fastboot("get_staged", str(path), out=out, timeout=20)
            return path.read_bytes()
        except (ValueError, subprocess.TimeoutExpired) as error:
            if attempt + 1 == attempts:
                raise
            print(f"Retrying RAM movie snapshot after {error}", flush=True)
            time.sleep(0.2)


def return_app_session(out, *, venus_export=False):
    try:
        if subprocess.check_output(["fastboot", "devices"], text=True, timeout=5).split() == [
            "xnuloader", "fastboot"
        ]:
            state = fastboot("getvar", "result", out=out)
            if re.search(r"^result: running\b", state, re.M):
                # Metal resets the phone on stop. Copy only the completed,
                # immutable camera recording while the loader still owns USB.
                try:
                    if venus_export:
                        path = out / "venus.raw"
                        fastboot("oem", "venus", out=out)
                        fastboot("get_staged", str(path), out=out, timeout=60)
                        with path.open("rb") as stream:
                            header = stream.read(32)
                        require(len(header) == 32 and header[:8] == b"VNSAVC01"
                                and int.from_bytes(header[24:32], "little") == path.stat().st_size,
                                "Invalid Venus RAM recording")
                finally:
                    fastboot("oem", "stop", out=out)
                    time.sleep(8)
    finally:
        subprocess.run([sys.executable, CEPHEUS / "a640/to-stock-fastboot.py",
                        out / "after-session.log", "--end-session"], check=True, timeout=160)


def boot(kit, out, manifest, timeout):
    serial = json.loads((kit / "ufs-install-proof.json").read_text())["device_serial"]
    devices = subprocess.check_output(["fastboot", "devices"], text=True, timeout=5).split()
    if devices == ["xnuloader", "fastboot"]:
        # Retry an interrupted stage only in the same kit's pre-run evidence directory.
        require((out / "kit-manifest.json").read_bytes() == (kit / "manifest.json").read_bytes()
                and (out / "gpt-current.bin").read_bytes() == (kit / "gpt-install.bin").read_bytes()
                and not (out / "started.txt").exists()
                and "Booting" in (out / "transport.log").read_text(),
                "Expected a verified stock launch interrupted before XNU started")
        require("board: cepheus" in fastboot("getvar", "board", out=out)
                and "usb: rx2 " in fastboot("getvar", "usb", out=out)
                and "result: idle" in fastboot("getvar", "result", out=out),
                "Expected idle Mi 9 RX2")
    else:
        require(devices == [serial, "fastboot"], "Expected the Mi 9 from the install proof in stock Fastboot")
        out.mkdir(parents=True, exist_ok=False)
        (out / "kit-manifest.json").write_bytes((kit / "manifest.json").read_bytes())
    subprocess.run([sys.executable, CEPHEUS / "boot-ufs.py", kit, "--seconds", str(timeout), "--out", out],
                   check=True)
    require((out / "gpt-current.bin").read_bytes() == (kit / "gpt-install.bin").read_bytes(),
            "GPT differs from the install proof")
    payload = proofs["xnup_payloads"]((out / "run.xnup").read_bytes())
    for tag, name in (("kernel", "kernel.macho"), ("ramdisk", "root.apfs"),
                      ("identity", "identity.bin"), ("platform", "platform.bin")):
        require(proofs["record"](payload[tag]) == manifest["files"][name], "Staged artifact hash mismatch")


def collect(kit, out, *, survey=False):
    manifest, level = validate(kit)
    require(survey or manifest.get("venus_stage") not in (15, 16, 17, 18, 19, 20), "Private Venus capture needs --venus-survey")
    if manifest.get("camera_mic") in (2, 3):
        require(level == 5 and manifest.get("camera_app_scenario") == "video" and not survey,
                "Codec discovery requires the automated camera profile")
        boot(kit, out, manifest, 0)
        started = time.monotonic()
        try:
            for offset in (15, 30, 45, 65):
                time.sleep(max(0, started + offset - time.monotonic()))
                data = movie_snapshot(out / f"mic-{offset}.raw", out).replace(b"\0", b"")
                (out / "kernel.log").write_bytes(data)
                if b"mic: done" in data:
                    break
        finally:
            return_app_session(out)
        return
    if survey:
        require(level == 5 and manifest.get("venus_probe") is True
                and manifest.get("camera_app_scenario") == "direct-preview",
                "Short survey needs the automated Venus preview profile")
    if level == 5:
        collect_app(kit, out, manifest, survey=survey)
        return
    duration = manifest.get("camera_capture_seconds", 0)
    timeout = SECONDS + duration
    boot(kit, out, manifest, timeout)
    deadline = time.monotonic() + timeout + 35
    capture_n = 0
    stop_requested = False
    while time.monotonic() < deadline:
        state = re.search(r"^result: (\S+)", fastboot("getvar", "result", out=out), re.M)
        require(state, "Missing loader result")
        if state[1] == "returned":
            break
        require(state[1] == "running", f"XNU ended without returning normally ({state[1]})")
        if not stop_requested:
            capture_n += 1
            path = out / f"live-camera-{capture_n:02d}.raw"
            fastboot("oem", "log", out=out)
            fastboot("get_staged", str(path), out=out, timeout=20)
            current = path.read_bytes().replace(b"\0", b"").decode(errors="replace")
            (out / "live-camera.log").write_text(current)
            if "camera: done" in current:
                fastboot("oem", "stop", out=out)
                stop_requested = True
        time.sleep(7 if duration else 3)
    else:
        raise ValueError("Timed camera run has not returned to RX2")
    fastboot("oem", "log", out=out)
    fastboot("get_staged", str(out / "camera.raw.log"), out=out, timeout=20)
    log = (out / "camera.raw.log").read_bytes().replace(b"\0", b"").decode(errors="replace")
    (out / "camera.log").write_text(log)
    selected = manifest.get("camera_sensor", "front")
    chip, chip_id, pin, supply = {
        "front": ("S5K3T1", "3141", 118, "CAM_VANA2"),
        "main": ("IMX586", "0586", 59, "CAM_VDIG0"),
        "ultrawide": ("IMX481", "0481", 94, "CAM_VANA3"),
    }[selected]
    name = re.escape(f"{selected} ({chip})")
    require(re.search(rf"^camera: cam={level}: the {name} camera", log, re.M)
            and "camera: done" in log and "panic(cpu" not in log, "Camera diagnostic did not finish")
    ids = re.findall(r"^camera: the (.+?) sensor's chip ID: 0x([0-9a-f]{4}) \(([^()\n]+)\)$", log, re.M)
    require(set(ids) == {(f"{selected} ({chip})", chip_id, "as Android expects")},
            f"The physical sensor ID was not verified as 0x{chip_id}")
    cmdline = re.findall(r"^cmdline: (.+)$", log, re.M)
    require(cmdline and all(set(manifest["bootargs"].split()) <= set(line.split()) and
                            not any(w.startswith("gpu_lease_pa=") for w in line.split())
                            for line in cmdline), "RX2 kernel command line differs from the camera profile")
    power = (f"GPIO{pin} {supply} high", "GPIO132 VIO high", f"GPIO{pin} restored", "GPIO132 restored", "powered down")
    require(all(re.search(r"^camera: " + re.escape(event) + r"$", log, re.M) for event in power)
            and re.search(r"^camera: PMIC L17A .* set 3000 mV .* \(ready, retained\)$", log, re.M),
            "Camera power or GPIO restoration was not verified")
    report = dict(camera_probe=manifest["camera_probe"], chip_id="0x" + chip_id, sensor=chip, status="returned",
                  gpio_restored=[pin, 132], vdig_setpoint_mv=3000,
                  ufs_write=False, gpt_matches=True, frame=None,
                  kernel_sha256=manifest["files"]["kernel.macho"]["sha256"])
    if selected != "front":
        rail, minimum, maximum = ("S5A", 1904, 2040) if selected == "main" else ("BOB", 3008, 4000)
        mv = re.findall(rf"^camera: PMIC {rail} .* set (\d+) mV .* \(ready, retained\)$", log, re.M)
        require(mv and all(minimum <= int(v) <= maximum for v in mv), "Missing VANA ready observation")
        report.update(vana_rail=rail, vana_setpoint_mv=int(mv[-1]))
        if manifest.get("camera_af") == 1:
            cal = re.search(rf"^camera: {chip} AF EEPROM vendor=3 product=40 macro=(\d+) infinity=(\d+) valid=1$",
                            log, re.M)
            report["calibration_valid"] = bool(cal and 0 < int(cal[2]) < int(cal[1]) < 1023)
    if level == 4:
        fastboot("oem", "recording", out=out)
        frame = out / ("stream.raw" if duration else "frame.raw")
        fastboot("get_staged", str(frame), out=out, timeout=45)
        if duration:
            report["stream"] = driver_stream(frame.read_bytes(), log, duration)
        else:
            report["frame"] = driver_frame(frame.read_bytes(), log, selected)
    (out / "camera-proof.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"{chip} {report['chip_id']} verified. Evidence in {out}", flush=True)


def poll_movie(movie, movie_log, status, out, *, trio=False):
    raw = movie_snapshot(movie_log, out, attempts=8 if trio else 4)
    if trio and not movie.digest:
        # Save the completed writer before export floods the rolling log.
        if b"VCLIP1 B " not in raw and b"VCLIP2 B " not in raw:
            # Periodic log backups survive an occasional failed screenshot.
            backup = out / "console-backup"
            backup.mkdir(exist_ok=True)
            elapsed = int(time.time() - float((out / "started.txt").read_text()))
            name = backup / f"{elapsed // 10 * 10:03d}.log"
            if not name.exists():
                name.write_bytes(raw.replace(b"\0", b""))
            if b"movie handoff result=ok " in raw:
                (out / "trio-writer.raw").write_bytes(raw)
        # Keep the transition between movie writers even after RX2 wraps.
        for cycle in re.findall(rb"venus-cycle: end=([0-9]+) frames=[0-9]+ closed=. released=. rearm=.", raw):
            saved = out / f"trio-end-{int(cycle)}.raw"
            if not saved.exists():
                saved.write_bytes(raw)
    # The compressor and the writer finish asynchronously. Preserve the
    # firmware shutdown even if it follows the application finish marker.
    if b"venus-app: released=" in raw and not (out / "venus-released.raw").exists():
        (out / "venus-released.raw").write_bytes(raw)
    movie.read(raw)
    if movie.count:
        print(f"RAM movie: {len(movie.rows)}/{movie.count} rows, parity={movie.parity_count}, "
              f"completed passes={movie.finished_pass}", flush=True)
    for line in re.findall(rb"(?:VCLIP[12] S |hakios: Camera: movie )[^\r\n\x00]{1,200}", raw):
        message = line.decode(errors="replace").strip()
        if message not in status:
            status.add(message)
            # movie-console.raw is reused for every export block. Save the
            # first completed writer snapshot before later rows overwrite
            # the last encoder/sink counters in the rolling console.
            if message == "hakios: Camera: movie finished error=0":
                final = out / "movie-final.raw"
                if not final.exists():
                    final.write_bytes(raw)
            print(message, flush=True)
            with (out / "movie-events.log").open("a") as events:
                events.write(message + "\n")


def collect_app(kit, out, manifest, *, survey=False):
    scenario = manifest.get("camera_app_scenario")
    captures = {
        "direct-preview": (118, 144, 158, 168, 177, 187, 198, 211, 227),
        "video": (118, 144, 162, 175, 187, 198, 208, 218, 228, 245, 260, 268, 276, 300),
    }.get(scenario, (130, 185, 193, 205, 211, 218, 228, 238, 248, 257, 266, 284))
    app = runpy.run_path(str(CEPHEUS / "nabu/prepare-camera-app.py"))
    evidence = app["evidence"]
    fast_poll = 260
    calibration = False
    camera_test = json.loads((kit / "bt-root.json").read_bytes())["camera_test"]
    trio = camera_test.get("movie_sensors")
    if trio:
        require(trio == ["main", "ultrawide", "front"] and scenario == "video" and not survey
                and manifest.get("venus_stage") == 21
                and camera_test["job"] == app["three_movies"](camera_test["movie_seconds"]),
                "Unexpected three-camera recording profile")
    boot(kit, out, manifest, 0)
    started = time.monotonic()
    wall_started = float((out / "started.txt").read_text())
    if manifest.get("venus_stage") in (15, 16, 17, 18, 19, 20):
        require(survey and not camera_test.get("lens_switch"), "Expected the private camera survey")
    if scenario == "direct-preview" and camera_test.get("lens_switch"):
        captures = (118, 144, 158, 168, 177, 187, 194, 201, 208, 215, 222, 230, 237, 244, 251, 258, 265, 272)
    if scenario == "video":
        calibration = camera_test["job"] == app["CALIBRATION_JOB"]
        if trio:
            duration = camera_test["movie_seconds"]
            offsets = (*range(8, duration - 5, 23), duration - 4, duration + 4,
                       duration + 11, duration + 19) if duration >= 66 else (7, 16, 23, 31)
            captures = (144, 175, 187, 198) + tuple(
                203 + i * (duration + 24) + t for i in range(3) for t in offsets)
            fast_poll = 240 + 3 * duration
        elif calibration:
            captures = (144, 175, 187, 198, 204, 206, 208, 210, 212, 215, 220, 228)
            fast_poll = 216
        elif camera_test["job"] == app["ULTRA_VIDEO_JOB"]:
            captures = (144, 162, 175, 187, 195, 201, 208, 215, 222, 230, 245, 260)
            fast_poll = 215
        elif camera_test["job"] in (app["ULTRA_SUSTAINED_JOB"], app["MAIN_RETURN_JOB"]):
            captures = (144, 175, 187, 198, 205, 222, 243, 264, 272, 280, 300)
            fast_poll = 263
        elif camera_test["job"] == app["WARM_VIDEO_JOB"]:
            captures = tuple(t if t < 198 else t + 40 for t in captures)
            fast_poll += 40
    if manifest.get("venus_probe"):
        # Retain early firmware/PAS observations before the UI wraps the console.
        # Board setup occurs in the early camera thread before app startup.
        # Two snapshots per boot, leaving movie and full preview timing alone.
        short = (22, 42) if manifest.get("venus_stage", 0) >= 2 else (45, 80)
        if manifest.get("venus_stage") == 13:
            short = (34, 48)
        elif manifest.get("venus_stage") == 14:
            short = (101, 114)
        elif manifest.get("venus_stage") in (15, 17, 19):
            short = (39, 53)
        elif manifest.get("venus_stage") in (16, 18, 20):
            short = (110, 124)
        captures = short if survey else (80,) + captures
    report = dict(camera_probe=manifest["camera_probe"], scenario=scenario, ufs_write=False, gpt_matches=True,
                  camera_sensor=manifest.get("camera_sensor", "front"), camera_af=manifest.get("camera_af", 0),
                  physical_touch=manifest.get("physical_touch", True),
                  physical_buttons=manifest.get("physical_buttons", True),
                  kernel_sha256=manifest["files"]["kernel.macho"]["sha256"], captures={})
    if trio:
        report.update(movie_sensors=trio, movie_seconds=camera_test["movie_seconds"])
    if "rear_avc" in camera_test:
        report["rear_avc"] = camera_test["rear_avc"]
    if camera_test.get("recording_sensor"):
        report["recording_sensor"] = camera_test["recording_sensor"]
    if manifest.get("venus_sensor"):
        report["venus_sensor"] = manifest["venus_sensor"]
    if camera_test.get("lens_switch"):
        report["lens_switch"] = True
    if calibration:
        report["calibration"] = True
        report["preview_mirrored"] = camera_test.get("preview_mirrored", False)
    proof = out / "camera-app-proof.json"
    movie = runpy.run_path(str(CEPHEUS / "nabu/camera-clip.py"))["Movie"]() if scenario == "video" else None
    movie_log = out / "movie-console.raw"
    status = set()

    def wait_for_capture(deadline):
        while time.monotonic() < deadline:
            if movie is not None and time.monotonic() >= started + 180:
                poll_movie(movie, movie_log, status, out, trio=bool(trio))
                if movie.digest:
                    return
            delay = 60
            if movie is not None:
                delay = 0.35 if time.monotonic() >= started + fast_poll else 2.5
            time.sleep(min(delay, max(0, deadline - time.monotonic())))

    try:
        if survey and manifest.get("venus_stage") in (11, 12, 13, 14, 15, 16, 17, 18, 19, 20):
            # Keep partial diagnostics if firmware stops during the buffer test.
            # Serialize with capture-live over the same RX2 staging buffer.
            wait_for_capture(started + (5 if manifest.get("venus_early") else 16))
            i = 0
            while time.monotonic() < started + 30 and i < 80:
                path = out / f"venus-{i:02d}.raw"
                fastboot("oem", "log", out=out)
                fastboot("get_staged", str(path), out=out, timeout=15)
                data = path.read_bytes().replace(b"\0", b"")
                path.with_suffix(".log").write_bytes(data)
                if b"venus-live: detached=" in data or b"panic(cpu" in data:
                    break
                time.sleep(0.06 if b"venus-live:" in data else 0.18)
                i += 1
        for seconds in captures:
            wait_for_capture(started + seconds)
            if movie and movie.digest:
                break  # RX2 shares its staging buffer between screenshots and the fast movie stream.
            capture = out / f"camera-{seconds:03d}s"
            actual_seconds = round(time.time() - wall_started, 3)
            code = subprocess.run([sys.executable, CEPHEUS / "capture-live.py",
                                   capture], timeout=85).returncode
            log = capture / "kernel.log"
            if log.is_file():
                observed = log.read_text(errors="replace")
                report["captures"][capture.name] = dict(
                    evidence(observed, sensor=camera_test.get("recording_sensor", manifest.get("camera_sensor")),
                             main_video=manifest.get("camera_main_video", False)),
                    captured_seconds_since_boot=actual_seconds)
                if movie is not None:
                    movie.read((capture / "kernel.raw").read_bytes())
                proof.write_text(json.dumps(report, indent=2) + "\n")
            if code:
                state = fastboot("getvar", "result", out=out)
                require(re.search(r"^result: running\b", state, re.M), "The Camera app session ended early")
        if movie is not None:
            export_movie(out, movie, movie_log, status, report, started, resumed=False)
    finally:
        return_app_session(out, venus_export=survey and manifest.get("venus_stage") in (15, 16, 17, 18, 19, 20)
                           and any(b"venus-sensor: export=" in p.read_bytes() for p in out.glob("camera-*/kernel.log")))
    if movie is not None:
        verify_movie(out)


def resume_movie(kit, out, copies):
    manifest, _ = validate(kit)
    require(manifest.get("camera_app_scenario") == "video"
            and (out / "kit-manifest.json").read_bytes() == (kit / "manifest.json").read_bytes()
            and not (out / "after-session.log").exists() and not (out / "camera-recording.mov").exists(),
            "Choose the unfinished evidence directory for this RAM movie kit")
    require(subprocess.check_output(["fastboot", "devices"], text=True, timeout=5).split()
            == ["xnuloader", "fastboot"], "Expected the live RX2 session")
    board = fastboot("getvar", "board", out=out)
    state = fastboot("getvar", "result", out=out)
    require("board: cepheus" in board and re.search(r"^result: running\b", state, re.M),
            "Expected the running Mi 9 RAM session")
    movie = runpy.run_path(str(CEPHEUS / "nabu/camera-clip.py"))["Movie"]()
    report = json.loads((out / "camera-app-proof.json").read_bytes())
    events = out / "movie-events.log"
    status = set(events.read_text().splitlines()) if events.is_file() else set()
    temporary_log = out / "movie-console.raw"
    saved = sorted(out.glob("camera-*/kernel.raw")) + [temporary_log]
    if copies is not None:
        saved += sorted(copies.glob("*.raw"))
    for path in saved:
        if path.is_file():
            movie.read(path.read_bytes())
    try:
        started = time.monotonic() - (time.time() - float((out / "started.txt").read_text()))
        export_movie(out, movie, temporary_log, status, report, started, resumed=True)
    finally:
        return_app_session(out)
    verify_movie(out)


def export_movie(out, movie, movie_log, status, report, started, *, resumed):
    trio = bool(report.get("movie_sensors"))
    data = movie.contents()
    while data is None:
        if time.monotonic() - started >= (2400 if movie.digest else 402 + 3 * report["movie_seconds"] if trio else 370):
            break
        poll_movie(movie, movie_log, status, out, trio=trio)
        data = movie.contents()
        if data is None:
            # After the last pass the exporter stops. Re-reading the
            # same terminal snapshot cannot recover earlier dropped rows.
            if movie.finished_pass >= movie.last_pass:
                break
            time.sleep(0.18 if trio else 0.35)
    report["exporter_status"] = sorted(status)
    report["movie_export"] = dict(expected_bytes=movie.size, rows=movie.count,
                                  received_rows=len(movie.rows), repaired_rows=movie.repaired,
                                  finished_pass=movie.finished_pass, resumed=resumed,
                                  protocol=movie.version, parity_rows=movie.parity_count, parity_planes=movie.parity_planes,
                                  device_sha256=movie.digest.decode() if movie.digest else None)
    (out / "camera-app-proof.json").write_text(json.dumps(report, indent=2) + "\n")
    require(data is not None, "No complete movie exported by the RAM capture session")
    (out / ("venus-movies.bin" if trio else "camera-recording.mov")).write_bytes(data)


def verify_calibration(result, preview_mirrored, report):
    """The preview may reflect horizontally. The displayed movie must never do so."""
    require(result["portrait_transform"], f"Unexpected MOV display transform. See {report}")
    checks = result.get("calibration", {})
    require(all(f"movie_{second}s" in checks for second in (1, 2, 3)) and
            any(k.startswith("camera-") for k in checks), "Missing reference target on screen or in MOV")
    for name, check in checks.items():
        mirrored = name.startswith("camera-") and preview_mirrored
        dot = "dot_top_right" if mirrored else "dot_top_left"
        require(check["square"] and check["upright"] and check[dot],
                f"{name} failed the geometry or reflection check. See {report}")


def verify_movie(out):
    movie = out / "camera-recording.mov"
    session = json.loads((out / "camera-app-proof.json").read_bytes())
    if session.get("movie_sensors"):
        runpy.run_path(str(CEPHEUS / "nabu/venus-trio.py"))["verify"](out, session, verify_movie)
        return
    screenshots = sorted(out.glob("camera-2*/screen.png")) if session.get("calibration") else []
    with tempfile.TemporaryDirectory() as work:
        verifier = Path(work) / "verify-camera-clip"
        subprocess.run(["xcrun", "swiftc", "-O", "-parse-as-library",
                        CEPHEUS / "nabu/verify-camera-clip.swift", "-o", verifier], check=True, timeout=120)
        result = json.loads(subprocess.check_output([verifier, movie, *screenshots], timeout=300))
    result["file"] = proofs["record"](movie.read_bytes())
    result["portrait_transform"] = result["transform"] == [0, 1, -1, 0, result["height"], 0]
    events = out / "movie-events.log"
    if events.exists():
        log = events.read_text()
        source = f"movie source {result['width']}x{result['height']} rotation="
        result["stock_portrait_source"] = source + "stock90" in log
        result["covers_one_minute"] = result["last_video_pts"] - result["first_video_pts"] >= 60
    report = out / "camera-video-proof.json"
    report.write_text(json.dumps(result, indent=2) + "\n")
    if session.get("calibration"):
        verify_calibration(result, session.get("preview_mirrored", False), report)
    print(f"Decoded {result['decoded_frames']} video frames in {result['duration_seconds']:.2f} s "
          f"({result['decoded_fps']:.3f} fps, {result['gaps_over_50ms']} gaps over 50 ms, "
          f"steady 30 fps for at least 60 s: {result['steady_30fps_one_minute_or_more']}). {movie}",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kit", type=Path)
    parser.add_argument("out", type=Path, nargs="?")
    parser.add_argument("--show", action="store_true", help="validate the kit without USB")
    parser.add_argument("--venus-survey", action="store_true",
                        help="read the two early probe snapshots and return before the first UI action")
    parser.add_argument("--resume-movie", action="store_true",
                        help="continue exporting after the previous host collector has exited")
    parser.add_argument("--console-copies", type=Path, help="directory of saved raw console snapshots for resume")
    a = parser.parse_args()
    try:
        if a.show:
            manifest, _ = validate(a.kit.resolve(strict=True))
            print(manifest["camera_probe"], "read-only RX2, RAM session")
        elif a.out is None:
            parser.error("Choose a fresh evidence directory")
        elif a.resume_movie:
            resume_movie(a.kit.resolve(strict=True), a.out.resolve(strict=True), a.console_copies)
        else:
            collect(a.kit.resolve(strict=True), a.out.resolve(), survey=a.venus_survey)
    except (OSError, ValueError, KeyError, struct.error, subprocess.SubprocessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
