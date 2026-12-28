#!/usr/bin/env python3
"""Attribute full reads, scaler output and still callbacks to individual RX2 sensor sessions."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy

APP = runpy.run_path(str(Path(__file__).with_name("prepare-camera-app.py")))
START = re.compile(r"camera: session (\d+) start source=")
END = re.compile(r"camera: session (\d+) ended ")


TIMING = re.compile(
    r"^hakios: camera: timing: 60 frames in ([0-9.]+) s .*?read ([0-9.]+), statistics ([0-9.]+), focus ([0-9.]+); "
    r"pictures on [0-9.]+ cores \(([0-9.]+) ms of processor a picture\); PrimaryScaler ([0-9.]+) ms x 60,",
    re.M)
PREFETCH = re.compile(r"^hakios: camera: cepheus: prefetched RAW frames 60/60, render ([0-9.]+) ms per frame$", re.M)


def movie_timing(block):
    """Average full 60-frame windows within one snapshot. Read is the wait remaining after prefetch."""
    windows = list(TIMING.finditer(block))
    samples = []
    for i, match in enumerate(windows):
        end = windows[i+1].start() if i+1 < len(windows) else len(block)
        segment = block[match.end():end].split("hakios: camera: timing:", 1)[0]
        render = PREFETCH.search(segment)
        if render:
            span, read, stats, focus, cpu, primary = map(float, match.groups())
            samples.append((span * 1000 / 60, read, stats, focus, cpu, primary, float(render[1])))
    if not samples:
        return {}
    fields = ("period_ms", "prefetch_wait_ms", "stats_ms", "focus_ms", "render_cpu_ms", "primary_ms", "render_wall_ms")
    return dict(windows=len(samples), **{k: round(sum(col) / len(samples), 3) for k, col in zip(fields, zip(*samples))})


def collect(directory):
    manifest = json.loads((directory / "kit-manifest.json").read_bytes())
    if not manifest.get("camera_sensor") or manifest.get("camera_probe") != "camera-app":
        raise ValueError("Expected one rear camera test directory")
    sessions = {}
    logs = sorted(directory.glob("camera-*/kernel.log"))
    final = directory / "movie-final.raw"
    if final.is_file():
        logs.append(final)
    for path in logs:
        text = path.read_bytes().replace(b"\0", b"").decode(errors="replace")
        if "panic(cpu" in text:
            raise ValueError(f"Kernel panic in {path}")
        starts = list(START.finditer(text))
        for i, match in enumerate(starts):
            sid = int(match[1])
            block = text[match.start():starts[i+1].start() if i+1 < len(starts) else len(text)]
            end = END.search(block)
            if end:
                block = block[:block.find("\n", end.start())] if "\n" in block[end.start():] else block
            records = APP["sessions"](block, main_video=manifest.get("camera_main_video", False))
            if not records or not records[0]["physical"]:
                continue
            row = records[0]
            key = row["lens"]
            spec = APP["SENSORS"][key]
            if key == "front" or not row["cameracaptured_full_min"]:
                continue
            chip = spec["chip"]
            if f"the {key} ({chip}) sensor's chip ID: 0x{spec['chip_id']} (as Android expects)" not in block:
                continue
            if sid in sessions and sessions[sid]["lens"] != key:
                raise ValueError("Conflicting session identities")
            entry = sessions.setdefault(sid, dict(id=sid, lens=key, chip=chip, reads_min=0,
                                                 primary=False, scaler_active=False, photos=[], focus_ready=False,
                                                 focus_changes=None, avc_samples=0, movie_start=False, avc_written_min=0, closed=None))
            entry["reads_min"] = max(entry["reads_min"], row["cameracaptured_full_min"])
            entry["focus_ready"] |= bool(re.search(rf"^camera: {chip} AF \w+ ready at infinity,", block, re.M))
            # Do not count milestones across overlapping console captures.
            # A callback belongs to this stream only within the session's own bounds.
            entry["primary"] |= bool(re.search(r"^hakios: camera: PrimaryScaler: the first picture given "
                                               r"\(\d+x\d+ .{4}\)", block, re.M))
            # The per-start marker is emitted after deliver returned true,
            # including re-open of a port already used in this process.
            entry["primary"] |= bool(re.search(rf"^hakios: camera: cepheus: lens sensor={spec['index']} "
                                               r"event=first us=[1-9]\d*$", block, re.M))
            for reads, missed, gap, skipped, final in re.findall(
                    rf"^hakios: camera: cepheus: recording sensor={spec['index']} raw=(\d+) missing=(\d+) "
                    r"max_gap_us=(\d+) pool_skipped=(\d+) final=([01])$", block, re.M):
                if int(reads) >= entry.get("recording", {}).get("raw_reads", 0):
                    entry["recording"] = dict(raw_reads=int(reads), sequence_gaps=int(missed),
                                              max_gap_us=int(gap), pool_skipped=int(skipped), final=final == "1")
            timing = movie_timing(block)
            if timing.get("windows", 0) > entry.get("movie_timing", {}).get("windows", 0):
                entry["movie_timing"] = timing
            # PrimaryScaler prints "first picture" once per output object, not
            # once per sensor start. On re-entry also track active graph work.
            # n_out counts calls, not successful callbacks, so keep it separate.
            entry["scaler_active"] |= bool(
                re.search(r"^hakios: camera: stream: the graph starts the stream ", block, re.M)
                and re.search(r"^hakios: camera: timing: .*; PrimaryScaler (?!0\.0 )\d+\.\d+ ms x [1-9]\d*,", block, re.M))
            for samples in re.findall(r"^hakios: cameracaptured: AVC samples=(\d+) ", block, re.M):
                entry["avc_samples"] = max(entry["avc_samples"], int(samples))
            entry["movie_start"] |= bool(re.search(r"^hakios: Camera: movie started$", block, re.M))
            for samples in re.findall(r"^hakios: cameracaptured: movie sink video=(\d+) type=0x61766331 ", block, re.M):
                entry["avc_written_min"] = max(entry["avc_written_min"], int(samples))
            # The summary is only written on close. A live movie may end the
            # RAM session while AF is still running, so retain its progress.
            for moves in re.findall(r"^hakios: camera: focus: the lens at \d+ after (\d+) moves ", block, re.M):
                entry["focus_changes"] = max(entry["focus_changes"] or 0, int(moves))
            for moves in re.findall(rf"^hakios: camera: cepheus: focus chip={chip} sensor={spec['index']} "
                                    r"samples=\d+ changes=(\d+)", block, re.M):
                entry["focus_changes"] = max(entry["focus_changes"] or 0, int(moves))
            for seq, w, h in re.findall(rf"^hakios: camera: cepheus: still delivered chip={chip} sensor={spec['index']} "
                                         r"seq=([1-9]\d*) output=(\d+)x(\d+) zoom=1\.000$", block, re.M):
                photo = dict(sequence=int(seq), width=int(w), height=int(h))
                if photo not in entry["photos"]:
                    entry["photos"].append(photo)
            if row["end"]:
                entry["closed"] = row["end"]
    observed = [sessions[sid] for sid in sorted(sessions)]
    # Each newly opened port must have a first picture. Re-use of that
    # port still requires actual still delivery plus processing on re-entry.
    seen, lenses = set(), []
    for r in observed:
        if r["primary"]:
            seen.add(r["lens"])
        if r["photos"] and r["lens"] in seen and (r["primary"] or r["scaler_active"]):
            lenses.append(r["lens"])
    result = dict(kernel_sha256=manifest["files"]["kernel.macho"]["sha256"], sessions=observed,
                  photo_round_trip=any(lenses[i:i+3] == ["main", "ultrawide", "main"] for i in range(len(lenses))))
    if (directory / "camera-video-proof.json").exists():
        result["movie_lens"] = verified_movie(directory, result)
    return result


def verified_movie(directory, result):
    """Match one physical encoder session to the file verified by AVFoundation."""
    video = json.loads((directory / "camera-video-proof.json").read_bytes())
    proof = json.loads((directory / "camera-app-proof.json").read_bytes())
    status = (directory / "movie-events.log").read_text().splitlines()
    data = (directory / "camera-recording.mov").read_bytes()
    transfer = proof["movie_export"]
    digest = hashlib.sha256(data).hexdigest()
    count = video["decoded_frames"]
    sources = [row for row in result["sessions"] if row["avc_written_min"] or row["movie_start"] or row["avc_samples"]]
    if len(sources) != 1:
        return None
    row = sources[0]
    # compress_video logs every 60 render calls, including inputs which
    # never reach the writer. Compare only the actual writer with the
    # number of MOV samples. An input milestone past the end additionally
    # needs a complete, matching sensor record covering those inputs.
    calls = row["avc_samples"]
    if calls < 60 or calls % 60:
        return None
    if calls > count:
        rec = row.get("recording", {})
        if not rec.get("final") or calls > rec["raw_reads"] - rec["pool_skipped"]:
            return None
    if (proof["scenario"] == "video" and proof["kernel_sha256"] == result["kernel_sha256"]
            and proof.get("recording_sensor", row["lens"]) == row["lens"]
            and row["primary"] and row["movie_start"]
            and 60 <= row["avc_written_min"] <= count
            and transfer["device_sha256"] == digest == video["file"]["sha256"]
            and transfer["expected_bytes"] == len(data) == video["file"]["bytes"]
            and count == video["encoded_samples"] and video["codec"] == "avc1"
            and "hakios: Camera: movie finished error=0" in status):
        return row["lens"]
    return None


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--require-pair", action="store_true", help="fail without 1x, 0.5x and 1x still callbacks")
    parser.add_argument("--require-movie", choices=("main", "ultrawide"), help="require AVC and a verified MOV from this lens")
    args = parser.parse_args()
    result = collect(args.directory)
    print(json.dumps(result, indent=2))
    if args.require_pair and not result["photo_round_trip"]:
        parser.error("Incomplete rear still sequence")
    if args.require_movie and result.get("movie_lens") != args.require_movie:
        parser.error("Expected MOV from " + args.require_movie)
