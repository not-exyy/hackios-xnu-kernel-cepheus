#!/usr/bin/env python3
"""Verify three Camera.app AVC movies from one read-only RX2 session."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy
import struct

HERE = Path(__file__).resolve().parent
AVC = runpy.run_path(str(HERE / "venus-app-report.py"))
check = AVC["check"]
SENSORS = ("main", "ultrawide", "front")
ORDER = (1, 2, 0)


def parts(data, export):
    check(len(data) == export["expected_bytes"] and len(data) >= 128 and
          sha256(data).hexdigest() == export["device_sha256"], "Invalid bundle size or checksum")
    magic, *lengths = struct.unpack_from("<8s3Q", data)
    check(magic == b"VNTRIO01" and sum(lengths) == len(data)-128, "Invalid movie bundle")
    pos = 128
    clips = []
    for i, size in enumerate(lengths):
        digest = data[32+i*32:64+i*32]
        clip = data[pos:pos+size]
        check((sha256(clip).digest() if size else bytes(32)) == digest, f"Bad device digest for clip {i+1}")
        clips.append(clip)
        pos += size
    return clips


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n")


def verify(out, session, decode):
    check(tuple(session["movie_sensors"]) == SENSORS, "Unexpected camera sequence")
    clips = parts((out / "venus-movies.bin").read_bytes(), session["movie_export"])
    for i, clip in enumerate(clips, 1):
        if not clip:
            continue
        child = out / f"clip-{i}"
        child.mkdir(exist_ok=True)
        proof = {k: session[k] for k in ("scenario", "camera_probe", "camera_sensor", "kernel_sha256",
                                         "gpt_matches", "ufs_write")}
        proof.update(ordinal=i, bundle_sha256=session["movie_export"]["device_sha256"],
                     movie_export=dict(device_sha256=sha256(clip).hexdigest(), expected_bytes=len(clip)))
        write_json(child / "camera-app-proof.json", proof)
        (child / "kit-manifest.json").write_bytes((out / "kit-manifest.json").read_bytes())
        (child / "camera-recording.mov").write_bytes(clip)
    for i, clip in enumerate(clips, 1):
        if clip:
            decode(out / f"clip-{i}")
    check(assess(out), "Camera series did not meet the requested profile. See venus-trio.json")


def timeline(out):
    """RX2 keeps a fixed prefix and a moving tail. Require a unique exact overlap."""
    stream = b""
    sources = []
    paths = sorted(out.glob("camera-*/kernel.log"))
    # Collectors save independent backups while the writer is running.
    # Their normal names are fixed intervals, order by actual acquisition.
    paths += list((out / "console-backup").glob("*.log"))
    paths.sort(key=lambda p: p.stat().st_mtime_ns)
    if (out / "trio-writer.raw").exists():
        paths.append(out / "trio-writer.raw")
    for path in paths:
        data = path.read_bytes().replace(b"\0", b"")
        if not stream:
            stream = data
        else:
            # Backup can be delayed by a screenshot and contain an older tail.
            anchor = stream[-8192:]
            if len(data) >= 8192 and anchor not in data and stream.count(data[-8192:]) == 1:
                continue
            check(len(anchor) == 8192 and data.count(anchor) == 1, f"Ambiguous RX2 overlap at {path}")
            stream += data[data.index(anchor)+len(anchor):]
        sources.append(str(path.relative_to(out)))
        if stream.count(b"movie handoff result=ok ") >= 3:
            break
    return stream, sources


def microphone(window):
    """Only cumulative HAL checkpoints between this writer's start and close."""
    records = re.findall(rb"^mic: Tavil HAL sec=(\d+) frames=(\d+) nonzero=(\d+) peak=(\d+) "
                         rb"skipped=(\d+) dry=(\d+) errors=(\d+)\r?$",
                         window.partition(b"venus-app: close frames=")[0], re.M)
    rows = [list(map(int, row)) for row in records]
    if len(rows) < 2:
        return dict(checkpoints=len(rows), active=False)
    first, last = rows[0], rows[-1]
    increasing = all(a[0] < b[0] and a[1] < b[1] and a[2] < b[2] for a, b in zip(rows, rows[1:]))
    return dict(checkpoints=len(rows), active=increasing and all(0 < r[2] <= r[1] and r[3] and not r[6] for r in rows),
                seconds_observed=last[0]-first[0], frames_delivered=last[1]-first[1],
                nonzero_delivered=last[2]-first[2], skipped_delta=last[4]-first[4],
                short_reads_delta=last[5]-first[5], errors_total=last[6])


def evidence(out, clips=None):
    session = json.loads((out / "camera-app-proof.json").read_bytes())
    manifest = json.loads((out / "kit-manifest.json").read_bytes())
    check(tuple(session["movie_sensors"]) == SENSORS and session["ufs_write"] is False
          and session["gpt_matches"] is True and manifest["venus_stage"] == 21
          and manifest["files"]["kernel.macho"]["sha256"] == session["kernel_sha256"],
          "Unexpected capture profile")
    raw, sources = timeline(out)
    config = re.search(rb"^venus-app: configuration=1\r?\n", raw, re.M)
    cycles = {}
    check(raw.count(b"venus-memory: worker reserve=33554432 table=81920") == 1,
          "Expected one common allocation for all movies")
    check(not re.search(rb"panic\(cpu|venus-app: (?:fallback|error )|venus-live: cleanup incomplete", raw),
          "Unexpected kernel or compressor failure")
    for match in re.finditer(rb"^venus-cycle: begin=(\d+)\r?\n(.*?)^venus-cycle: end=\1 frames=(\d+) "
                             rb"closed=(\d) released=(\d) rearm=(\d)\r?\n", raw, re.S | re.M):
        cycle, frames, closed, released, rearm = map(int, match.group(1, 3, 4, 5, 6))
        check(cycle not in cycles and frames, f"Unexpected or empty cycle {cycle}")
        cycles[cycle] = (match.group(), frames, closed, released, rearm)
    sizes = list(map(int, re.findall(rb"movie handoff result=ok bytes=(\d+)", raw)))
    if clips is not None:
        check(sizes == list(map(len, clips)), "Camera handoffs and bundle sizes differ")
    check(config and len(cycles) == len(sizes) == 3 and all(sizes),
          f"Expected three complete cycles and movies, saw cycles {sorted(cycles)} and sizes {sizes}")
    check(sorted(cycles) == list(range(min(cycles), min(cycles)+3)), "Non-consecutive cycles")
    # RAW statistics are emitted by the capture worker. Its Stop may
    # follow HFI shutdown and even the next warmup, but precedes the
    # next writer's Start. Bind readings using active writer intervals.
    starts = list(re.finditer(rb"^venus-app: start 1280x720 avc1\r?$", raw, re.M))
    check(len(starts) == 3, "Expected exactly three Camera writer starts")
    windows = [raw[m.start():starts[i+1].start() if i+1 < len(starts) else len(raw)]
               for i, m in enumerate(starts)]
    results = []
    for i, cycle in enumerate(sorted(cycles)):
        raw, frames, closed, released, rearm = cycles[cycle]
        check(closed == released == rearm == 1, f"Cycle {cycle} did not close cleanly")
        check(raw.count(b"venus-avc: publish=0 slots=20 bound=20") == 1 and
              raw.count(b"venus-avc: pool_released=1") == 1, "Missing Venus buffer lifecycle")
        # Kernel HFI status may interrupt the camera prefix. Only allow
        # a whole, successful response. No field value is inferred.
        sensors = re.findall(rb"cephe(?:venus-avc: phase=\d+ next=\d+ expected=0 cursor=\d+ "
                             rb"rx=0x[0-9a-f]+ bytes=\d+ rc=0 err=0\r?\n)?us: recording "
                             rb"sensor=(\d+) raw=(\d+) missing=(\d+) "
                             rb"max_gap_us=(\d+) pool_skipped=(\d+) final=(\d)", windows[i])
        check(sensors and {int(row[0]) for row in sensors} == {ORDER[i]}, f"Wrong sensor in cycle {cycle}")
        child = out / f"clip-{i+1}"
        if clips is not None:
            check((child / "camera-recording.mov").read_bytes() == clips[i], "Clip differs from bundle")
            check((child / "kit-manifest.json").read_bytes() == (out / "kit-manifest.json").read_bytes(),
                  "Clip belongs to another kit")
        # The compressor hook is installed once per process, before any movies.
        for name, contents in (("config", config.group()), ("cycle", raw)):
            target = child / ("camera-" + name)
            target.mkdir(parents=True, exist_ok=True)
            (target / "kernel.log").write_bytes(contents)
        if clips is None:
            events, encoded, writer = AVC["observations"](child)
            sent, returned, received, distinct, idr = map(int, events["counts"])
            first, last = map(int, events["times"][1:3])
            rate = int(events["total"][1])
            check(sent == received == frames == int(events["close"][0]) == int(events["released"][0])
                  and frames <= returned <= frames+1 and last > first
                  and rate == (frames-1)*10**9//(last-first)
                  and sorted(encoded) == [1, *range(120, frames+1, 120)]
                  and sorted(writer) == [1, *range(60, frames+1, 60)], "Incomplete cycle counters")
            report = dict(camera_pid=int(events["open"][0]), frames=frames, hfi_fps=rate/1000,
                          distinct_vcl=distinct, idr=idr, writer_checkpoints=len(writer),
                          hottest_c=int(events["peak"][0])/10, handoff_bytes=sizes[i])
        else:
            report = AVC["report"](child)
            proof = json.loads((child / "camera-video-proof.json").read_bytes())
            check(report["frames"] == frames and proof["transform"] == [0, 1, -1, 0, 720, 0],
                  f"Wrong frame count or rotation for {SENSORS[i]}")
            report.update(portrait_transform=proof["portrait_transform"],
                          audio_verified=proof.get("audio_verified", False),
                          audio_timeline_verified=proof.get("audio_timeline_verified", False),
                          audio_signal_verified=proof.get("audio_signal_verified", False),
                          audio_pcm_tracks=proof.get("audio_pcm_tracks", []))
        if manifest.get("camera_mic") == 4:
            report["microphone"] = microphone(windows[i])
        report.update(sensor=SENSORS[i], sensor_index=ORDER[i], cycle=cycle,
                      snapshots=sources,
                      raw_frames_observed=int(sensors[-1][1]), raw_missing=int(sensors[-1][2]),
                      raw_final=bool(int(sensors[-1][-1])), raw_max_gap_ms=int(sensors[-1][3])/1000,
                      pool_skipped=int(sensors[-1][4]))
        if clips is not None:
            write_json(child / "venus-app.json", report)
        results.append(report)
    check(len({r["camera_pid"] for r in results}) == 1, "Camera process changed")
    return results


def assess(out):
    target = out / "venus-trio.json"
    try:
        session = json.loads((out / "camera-app-proof.json").read_bytes())
        clips = parts((out / "venus-movies.bin").read_bytes(), session["movie_export"])
        results = evidence(out, clips)
        stable = all(r["cadence"]["steady_30fps_one_minute_or_more"] for r in results)
        long_capture = all(r["frames"] > 2700 and r["cadence"]["duration_seconds"] >= 120 for r in results)
        audio = all(r["audio_verified"] is True for r in results)
        mic = json.loads((out / "kit-manifest.json").read_bytes()).get("camera_mic") == 4
        sustained = session["movie_seconds"] == 130
        input_active = all(r.get("microphone", {}).get("active", False) for r in results)
        passed = (stable and (not sustained or long_capture)
                  and (not mic or (audio and (not sustained or input_active))))
        write_json(target, dict(hardware_sequence=True, steady=stable, long_capture=long_capture,
                                microphone_requested=mic, microphone_active=input_active,
                                audio_verified=audio, passed=passed, recordings=results))
        print(f"Three hardware movies, steady 720p30={stable}, two minutes each={long_capture}, audio={audio}")
        return passed
    except (ValueError, KeyError, OSError, struct.error) as error:
        write_json(target, dict(hardware_sequence=False, error=str(error)))
        raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("--logs-only", action="store_true", help="Check driver and writer only, without MOV claims")
    args = parser.parse_args()
    if args.logs_only:
        write_json(args.session / "venus-cycles.json", dict(source="console", recordings=evidence(args.session)))
        raise SystemExit(0)
    raise SystemExit(0 if assess(args.session) else 1)

