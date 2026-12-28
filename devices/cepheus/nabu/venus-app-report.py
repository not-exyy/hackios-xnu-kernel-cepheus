#!/usr/bin/env python3
"""Check one stage-21 Camera.app recording, independently of its frame rate.

Use the saved RAM session directory. The kernel logs one Annex B byte count
per 120 frames, the app and writer log AVCC size and PTS every 60 frames.
Check those checkpoints, the HFI totals, the MOV itself and AVFoundation's
decode report. These counters do not authenticate every individual picture.
"""
import argparse
from fractions import Fraction
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import runpy
import struct

SINK = runpy.run_path(str(Path(__file__).with_name("verify-rear-sink.py")))
box, boxes = SINK["box"], SINK["boxes"]

# Exact parameter sets before every IDR in mi9-camera-venus-imxlong3-20261227
# venus.raw (sha256 20c7db105ed9bf535b7267fa43e5fc0c75632214d4b357e78ac47d7dc93e085f).
SPS = bytes.fromhex("6742801fda014016e806d0a135")
PPS = bytes.fromhex("68ce06f2")
AVCC = b"\x01" + SPS[1:4] + b"\xff\xe1" + struct.pack(">H", len(SPS)) + SPS + b"\x01" + struct.pack(">H", len(PPS)) + PPS
IDR_EXTRA = 8 + len(SPS) + len(PPS)


def check(ok, why):
    if not ok:
        raise ValueError(why)


def observations(folder):
    paths = sorted(folder.glob("camera-*/kernel.log"))
    check(paths, "Missing camera snapshots")
    paths += [folder / name for name in ("movie-console.raw", "movie-final.raw", "venus-released.raw") if (folder / name).is_file()]
    # The emitter is asynchronous. Do not impose its order on kernel events.
    # Within either sequence one index may appear again only in another snapshot.
    events, encoded, video = {}, {}, {}
    patterns = {
        "stage": r"venus-live: stage=21 mmcx=256 gcc_before=\S+ claim=1",
        "ready": r"venus-app: ready=1 pid_gate=1",
        "configuration": r"venus-app: configuration=1",
        "decision": r"venus-app: first armed=1 avc720=1 busy=0 pixel=0x34323076 size=1280x720",
        "start": r"venus-app: start 1280x720 avc1",
        "peak": r"venus-app: peak=(\d+)",
        "open": r"venus-app: open pid=([1-9]\d*) error=0",
        "first": r"venus-bench: first VCL nal=5 header=0x65 offset=\d+ bytes=(\d+) flags=\S+ pts=33333 tag=\d+",
        "counts": r"venus-bench: sent=(\d+) ebd=(\d+) received=(\d+) distinct=(\d+) idr=(\d+) configs=\d+ empty=\d+ untagged=\d+",
        "times": r"venus-bench: start_us=(\d+) first_us=(\d+) last_us=(\d+) eos_us=(\d+)",
        "total": r"venus-bench: bytes=(\d+) fps_milli=(\d+) max_gap_us=(\d+) eos=1 complete=1",
        "close": r"venus-app: close frames=(\d+) reason=(stop|stream|eod|suspend|dealloc)",
        "closed": r"venus-avc: closed=1",
        "cleanup": r"venus-live: detached=1 restored=1 fault=0 value=0 retained=0",
        "released": r"venus-app: released=1 frames=(\d+)",
    }
    for path in paths:
        text = path.read_bytes().replace(b"\0", b"").decode(errors="replace")
        check(not re.search(r"venus-app: (?:fallback|error |.*reason=fallback)|venus-input: .*software=1", text),
              f"Software fallback or encoder error in {path.name}")
        check(not re.search(r"panic\(cpu|venus-pace: thermal stop|venus-bench: bad FBD|venus-live: cleanup incomplete", text),
              f"Kernel or Venus failure in {path.name}")
        # A kernel peak can interrupt the stream's VideoRecordingInProgress
        # print. Accept only the complete event embedded in that exact word.
        text = re.sub(r"^hakios: camera: stream: movie VideoR(venus-app: peak=\d+)\r?\n"
                      r"(?=ecordingInProgress = <CFBoolean )", r"\1\n", text, flags=re.M)
        # The display thread can interrupt the optional marker diagnostics.
        # They carry no picture or lifecycle evidence. Mandatory events
        # and both sets of picture checkpoints still require whole records.
        seen = {}
        last = {"encoded": 0, "video": 0}
        for line in text.splitlines():
            # The framebuffer prints the pause counter in several writes.
            # A complete encoder milestone may follow it without a newline.
            # Preserve the full Venus record and compare it to the independent sink.
            if line.startswith("MiniIOMobileFramebuffer: from one frame to the next: ") and line.count("venus-app:") == 1:
                line = re.sub(r"^MiniIOMobileFramebuffer: from one frame to the next: \d+ times under 10 ms, "
                              r"\d+ under 18, \d+ under 26, \d+ under 35, \d+ longer \(the longest \d+ ms\); "
                              r"half under \d+ ms, 95 in 100 under \d+ ms; \d+ pauses(?=venus-app: video=)",
                              "", line, count=1)
            if not line.startswith(("venus-app:", "venus-bench:", "venus-live: stage=",
                                    "venus-live: detached=", "venus-avc: closed=")):
                continue
            match = re.fullmatch(r"venus-app: encoded=(\d+) bytes=(\d+) arrival=(\d+)", line)
            if match:
                n, size, arrival = map(int, match.groups())
                check(n > last["encoded"] and encoded.setdefault(n, (size, arrival)) == (size, arrival),
                      f"Conflicting or unordered Venus output {n}")
                last["encoded"] = n
                continue
            match = re.fullmatch(r"venus-app: video=(\d+) bytes=(\d+) pts=(-?\d+)/([1-9]\d*)", line)
            if match:
                n, size, pts, scale = map(int, match.groups())
                row = size, Fraction(pts, scale)
                check(n > last["video"] and video.setdefault(n, row) == row,
                      f"Conflicting or unordered app sample {n}")
                last["video"] = n
                continue
            if line.startswith("venus-app: marker "):
                continue
            for key, pattern in patterns.items():
                match = re.fullmatch(pattern, line)
                if match:
                    check(key not in seen and events.setdefault(key, match.groups()) == match.groups(),
                          f"Duplicate or conflicting {key} evidence")
                    seen[key] = len(seen)
                    break
            else:
                check(line.startswith("venus-bench: config "), f"Unexpected Venus event: {line[:160]}")
        for sequence in (("stage", "ready", "open", "first", "counts", "times", "total",
                          "closed", "cleanup", "released"), ("configuration", "decision", "start", "open", "close")):
            order = [seen[key] for key in sequence if key in seen]
            check(order == sorted(order), f"Out-of-order session events in {path}")
    missing = patterns.keys() - events.keys()
    check(not missing, "Missing stage-21 evidence: " + ", ".join(sorted(missing)))
    check(video and video == SINK["milestones"](folder), "App and Camera writer checkpoints differ")
    return events, encoded, video


def pictures(data, tables, count):
    """Walk video chunks only. Check each single-slice AVCC sample and sync flag."""
    def rows(tag, fmt, skip=8):
        start, end = box(data, *tables, tag)
        check(end - start >= skip and data[start:start+4] == bytes(4), f"Invalid {tag!r}")
        n, = struct.unpack_from(">I", data, start + skip - 4)
        check(0 < n <= count and end - start == skip + n * struct.calcsize(fmt), f"Bad {tag!r} count")
        return list(struct.iter_unpack(fmt, memoryview(data)[start+skip:end]))

    start, end = box(data, *tables, b"stsd")
    lo, hi = box(data, start+8, end, b"avc1")
    check(hi - lo >= 78 and struct.unpack_from(">HH", data, lo+24) == (1280, 720), "Expected 720p avc1")
    # QuickTime can terminate the extensions with a four-byte zero size.
    if data[hi-4:hi] == bytes(4):
        hi -= 4
    a, b = box(data, lo+78, hi, b"avcC")
    check(data[a:b] == AVCC, "SPS/PPS differ from the IMX586 Venus profile")
    sizes = [size for size, in rows(b"stsz", ">I", 12)]
    sync = [index for index, in rows(b"stss", ">I")]
    chunks = rows(b"stsc", ">III")
    tags = [tag for tag, _, _ in boxes(data, *tables) if tag in (b"stco", b"co64")]
    check(len(tags) == 1, "Missing or ambiguous video chunk offsets")
    offsets = rows(tags[0], ">I" if tags[0] == b"stco" else ">Q")
    media = [(a, b) for tag, a, b in boxes(data, 0, len(data)) if tag == b"mdat"]
    check(len(sizes) == count and chunks[0][0] == 1, "Bad video sample layout")
    annex, idrs, unique = {}, [], set()
    chunks.append((len(offsets)+1, 0, 0))
    for (first, per_chunk, desc), (end, _, _) in zip(chunks, chunks[1:]):
        check(first < end <= len(offsets)+1 and 0 < per_chunk <= count and desc == 1, "Bad chunk mapping")
        for (offset,) in offsets[first-1:end-1]:
            for _ in range(per_chunk):
                n = len(annex) + 1
                check(n <= count, "Excess video samples")
                size = sizes[n-1]
                check(size > 5 and any(a <= offset and offset + size <= b for a, b in media),
                      f"Sample {n} outside mdat")
                length, header = struct.unpack_from(">IB", data, offset)
                check(length + 4 == size and header in (0x41, 0x65), f"Unexpected AVC picture {n}")
                # Firmware-side diagnostics retain only the prefix. The
                # AVFoundation decoder compares every frame independently.
                if n <= 2700:
                    unique.add(sha256(memoryview(data)[offset+4:offset+size]).digest())
                if header == 0x65:
                    idrs.append(n)
                # The 4-byte length replaces a 4-byte start code. Venus also
                # emits SPS/PPS before IDRs and zero pads each AU to 16 bytes.
                annex[n] = (size + (IDR_EXTRA if header == 0x65 else 0) + 15) & ~15
                offset += size
    check(len(annex) == count and sync == idrs and sync[0] == 1, "Wrong IDR or video sample table")
    return annex, len(idrs), len(unique)


def cadence(data, tables, scale, count, proof):
    indices = list(range(1, count+1))
    pts = SINK["timing"](data, tables, b"stts", count, indices)
    if any(tag == b"ctts" for tag, _, _ in boxes(data, *tables)):
        offsets = SINK["timing"](data, tables, b"ctts", count, indices)
        pts = {i: pts[i]+offsets[i] for i in indices}
    gaps = [(pts[i] - pts[i-1])/scale for i in indices[1:]]
    duration = proof["duration_seconds"]
    check(min(gaps) > 0 and math.isfinite(duration) and duration > 0, "Invalid movie timeline")
    span = (pts[count] - pts[1])/scale
    first = proof["first_video_pts"]
    fps = count/duration
    seconds = [0] * int(duration)
    for t in pts.values():
        when = first + (t - pts[1])/scale
        if 0 <= when < len(seconds):
            seconds[int(when)] += 1
    late = sum(g > 0.050001 for g in gaps)
    check(abs(proof["last_video_pts"] - first - span) <= 1/scale
          and math.isclose(proof["decoded_fps"], fps)
          and math.isclose(proof["max_frame_gap_seconds"], max(gaps), abs_tol=1e-6)
          and proof["gaps_over_50ms"] == late and seconds == proof["frames_per_full_second"],
          "AVFoundation cadence differs from the MOV sample tables")
    stable = (duration >= 60 and abs(fps - 30) <= 0.1 and not late
              and all(29 <= n <= 31 for n in seconds) and proof["distinct_decoded_images"] == count)
    check(stable == proof["steady_30fps_one_minute_or_more"], "Conflicting AVFoundation stability result")
    return dict(duration_seconds=duration, span_seconds=span, fps=fps, frames_per_full_second=seconds,
                max_gap_ms=max(gaps)*1000, gaps_over_50ms=late, steady_30fps_one_minute_or_more=stable)


def report(folder):
    manifest = json.loads((folder / "kit-manifest.json").read_bytes())
    app = json.loads((folder / "camera-app-proof.json").read_bytes())
    proof = json.loads((folder / "camera-video-proof.json").read_bytes())
    check(manifest.get("venus_stage") == 21 and manifest.get("venus_probe") is True
          and [arg for arg in manifest["bootargs"].split() if arg.startswith("venus_stage=")] == ["venus_stage=21"]
          and manifest["camera_sensor"] == app["camera_sensor"] == "main"
          and manifest["camera_app_scenario"] == app["scenario"] == "video"
          and manifest["camera_probe"] == app["camera_probe"] == "camera-app"
          and manifest["files"]["kernel.macho"]["sha256"] == app["kernel_sha256"]
          and app["ufs_write"] is False and app["gpt_matches"] is True, "Expected stage-21 Camera.app evidence")
    events, encoded, video = observations(folder)
    data = (folder / "camera-recording.mov").read_bytes()
    digest = sha256(data).hexdigest()
    check(digest == proof["file"]["sha256"] == app["movie_export"]["device_sha256"]
          and len(data) == proof["file"]["bytes"] == app["movie_export"]["expected_bytes"],
          "MOV differs from the RAM export or decode proof")
    count = proof["encoded_samples"]
    if count > 2700:
        check(any(re.search(rb"^venus-app-window: distinct_prefix=2700\r?$", f.read_bytes(), re.M)
                  for f in folder.glob("camera-*/kernel.log")), "Missing bounded Venus statistics marker")
    sent, returned, received, distinct, idr = map(int, events["counts"])
    check(60 <= count and count == proof["decoded_frames"] == sent == received
          == int(events["close"][0]) == int(events["released"][0]) and count <= returned <= count+1,
          "Frame totals differ between XNU, Camera and the MOV")
    check((proof["codec"], proof["width"], proof["height"], proof["avc_profile_idc"],
           proof["avc_level_idc"], proof["avc_entropy"]) == ("avc1", 1280, 720, 66, 31, "CAVLC")
          and proof["avc_slice_count_histogram"] == {"1": count} and 1 < proof["distinct_decoded_images"] <= count,
          "Unexpected AVFoundation decode or AVC profile")
    writer = SINK["compare"](data, video)
    check(writer["verified"] and writer["encoded_samples"] == count, "Incomplete Camera checkpoints")
    scale, tables = SINK["video_tables"](data)
    annex, idrs, unique = pictures(data, tables, count)
    check(idr == idrs == proof["sync_samples"] == proof["avc_idr_samples"] and distinct == unique,
          "HFI and MOV picture identities differ")
    start, first, last, eos = map(int, events["times"])
    total, rate, gap = map(int, events["total"])
    check(0 < start <= first < last <= eos and (count-1)*10**9//(last-first) == rate
          and 0 < gap <= last-first, "Invalid HFI timing")
    check(sorted(encoded) == [1, *range(120, count+1, 120)] and encoded[1][1] == first
          and int(events["first"][0]) == annex[1] and sum(annex.values()) == total,
          "Missing Venus checkpoints or mismatched Annex B byte total")
    previous, previous_index = 0, 0
    for n in sorted(encoded):
        size, arrival = encoded[n]
        check(size == annex[n] and previous < arrival <= last and (n != count or arrival == last)
              and (n == 1 or arrival - previous <= gap * (n - previous_index)),
              f"Venus checkpoint {n} differs from MOV or timeline")
        previous, previous_index = arrival, n
    check(last - previous <= gap * (count - previous_index), "Inconsistent final HFI gap")
    movie = cadence(data, tables, scale, count, proof)
    peak = int(events["peak"][0])
    check(0 < peak < 700, "Unexpected TSENS peak")
    return dict(passed=True, hardware_encoded=True, stage=21, hottest_c=peak/10, kernel_sha256=app["kernel_sha256"],
                movie_sha256=digest, camera_pid=int(events["open"][0]), frames=count, idr=idrs,
                distinct_decoded_images=proof["distinct_decoded_images"], audio_tracks=proof["audio_tracks"],
                sps=SPS.hex(), pps=PPS.hex(), writer=writer, cadence=movie,
                hfi=dict(annex_b_bytes=total, checkpoints=sorted(encoded), distinct_vcl=distinct, distinct_window_frames=min(count, 2700),
                         fps=rate/1000, max_gap_ms=gap/1000, elapsed_seconds=(last-first)/1e6))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("session", type=Path)
    cli.add_argument("--require-stable", action="store_true", help="Require a steady 30 fps minute in the MOV")
    args = cli.parse_args()
    try:
        result = report(args.session)
        if args.require_stable and not result["cadence"]["steady_30fps_one_minute_or_more"]:
            result.update(passed=False, error="No steady 30 fps minute in the MOV")
    except (OSError, ValueError, KeyError, TypeError, struct.error, OverflowError) as error:
        result = dict(passed=False, hardware_encoded=False, error=str(error))
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["passed"] else 1)
