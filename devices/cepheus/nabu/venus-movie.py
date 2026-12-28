#!/usr/bin/env python3
"""Verify a VNSAVC01 RAM capture and remux the original H.264 pictures to MOV."""

import argparse
import hashlib
import io
import json
import re
import struct
import tempfile
from collections import Counter
from fractions import Fraction
from pathlib import Path
from statistics import median

import av


HEADER = struct.Struct("<8sIIIIQ")
RECORD = struct.Struct("<IIQQ")
SOURCES = {0: "synthetic", 1: "IMX586", 2: "IMX481", 3: "S5K3T1"}
WIDTH, HEIGHT = 1280, 720
US = 1_000_000
# The median of an even number of integer intervals can end in half a us.
TICK = Fraction(1, 2 * US)
START_CODE = re.compile(b"\x00\x00+\x01")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sample(au, i):
    """Independently predict the MOV sample, replacing Annex B framing only."""
    prefix, *nals = START_CODE.split(au.rstrip(b"\0"))
    require(not prefix and nals and all(len(n) >= 2 and not n[0] & 128 for n in nals),
            f"invalid Annex B at frame {i}")
    types = [n[0] & 31 for n in nals]
    require(all(0 < kind < 24 for kind in types), f"unexpected NAL type at frame {i}")
    require((1 in types) != (5 in types), f"missing or mixed VCL at frame {i}")
    sync = 5 in types
    require(i or sync, "first frame is not an IDR")
    if sync:
        headers = types[:types.index(5)]
        require(7 in headers and 8 in headers, f"IDR without SPS/PPS at frame {i}")
    return sync, b"".join(len(n).to_bytes(4, "big") + n for n in nals)


def parse(raw):
    require(len(raw) >= HEADER.size, "truncated RAM header")
    magic, w, h, count, source, total = HEADER.unpack_from(raw)
    require(magic == b"VNSAVC01" and (w, h) == (WIDTH, HEIGHT), "unknown format or dimensions")
    require(total == len(raw) and source in SOURCES, "incorrect RAM length or source")
    require(count >= 2, "at least two frames are needed to measure the last duration")
    capture, arrival, units = [], [], []
    pos = HEADER.size
    for i in range(count):
        require(pos + RECORD.size <= total, f"missing record {i}")
        size, index, start, end = RECORD.unpack_from(raw, pos)
        pos += RECORD.size
        require(index == i and size and pos + size <= total, f"bad index or size at frame {i}")
        require(start <= end and (not i or (start > capture[-1] and end > arrival[-1])),
                f"non-monotonic timestamps or negative latency at frame {i}")
        capture.append(start)
        arrival.append(end)
        units.append(raw[pos:pos + size])
        pos += size
    require(pos == total, "trailing RAM data")
    return source, capture, arrival, units


def intervals(times):
    return [b - a for a, b in zip(times, times[1:])]


def p95(values):
    return sorted(values)[(95 * len(values) - 1) // 100]


def cadence(times):
    """Use observed half-open seconds only. Never count the extrapolated tail."""
    gaps = intervals(times)
    span = times[-1] - times[0]
    seconds = span // US
    counts = Counter()
    for t in times:
        sec = (t - times[0]) // US
        if sec < seconds:
            counts[sec] += 1
    # Do not let a damaged timestamp allocate an unbounded array of zeros.
    bins = [counts[i] for i in range(seconds)] if seconds <= max(3600, len(times)) else None
    good = sum(29 <= n <= 31 for n in counts.values())
    fps = len(gaps) * US / span
    return {
        "first_us": times[0], "last_us": times[-1], "elapsed_us": span, "fps": fps,
        "min_gap_us": min(gaps), "median_gap_us": median(gaps),
        "p95_gap_us": p95(gaps), "max_gap_us": max(gaps),
        "gaps_over_50ms": sum(g > 50_000 for g in gaps),
        "gaps_over_150ms": sum(g > 150_000 for g in gaps),
        "full_seconds": seconds, "frames_per_full_second": bins, "seconds_29_to_31": good,
        "min_frames_per_full_second": 0 if len(counts) < seconds else min(counts.values(), default=None),
        "max_frames_per_full_second": max(counts.values(), default=None),
        "steady_30fps_one_minute_or_more": (
            seconds >= 60 and good == seconds and max(gaps) <= 50_000 and 29.9 <= fps <= 30.1
        ),
    }


def mux(path, units, pts, duration):
    scale = str(TICK.denominator)
    options = {"video_track_timescale": scale, "movie_timescale": scale}
    # Import the actual encoder's parameter sets from its first access unit.
    with av.open(io.BytesIO(units[0]), format="h264") as src:
        template = src.streams.video[0]
        ctx = template.codec_context
        require((ctx.width, ctx.height) == (WIDTH, HEIGHT), "SPS dimensions mismatch")
        with av.open(str(path), "w", format="mov", options=options) as dst:
            stream = dst.add_stream_from_template(template)
            stream.time_base = TICK
            for i, au in enumerate(units):
                packet = av.Packet(au)
                packet.stream = stream
                packet.is_keyframe = sample(au, i)[0]
                packet.time_base = TICK
                packet.pts = packet.dts = pts[i]
                packet.duration = duration[i]
                dst.mux(packet)


def y_hash(frame):
    plane = frame.planes[0]
    require(frame.format.name in ("yuv420p", "yuvj420p") and plane.line_size >= WIDTH,
            "expected 8-bit 4:2:0")
    data = memoryview(plane)
    if plane.line_size == WIDTH:
        return hashlib.sha256(data[:WIDTH * HEIGHT]).digest()
    digest = hashlib.sha256()
    for row in range(HEIGHT):
        offset = row * plane.line_size
        digest.update(data[offset:offset + WIDTH])
    return digest.digest()


def verify(path, units, pts, duration):
    seen, repeats = set(), []
    packets = decoded = idrs = 0
    count = len(units)
    with av.open(str(path)) as movie:
        require(len(movie.streams) == 1 and len(movie.streams.video) == 1, "unexpected tracks")
        stream = movie.streams.video[0]
        require(stream.codec_context.name == "h264" and stream.time_base == TICK and
                stream.frames == count and stream.duration == pts[-1] + duration[-1],
                "MOV codec, sample count or timeline mismatch")
        stream.codec_context.options = {"err_detect": "explode"}
        # demux also supplies the flush packet for delayed decoder output.
        for packet in movie.demux(stream):
            if packet.size:
                i = packets
                require(i < count and packet.pts == packet.dts == pts[i] and
                        packet.duration == duration[i], f"MOV timestamp mismatch at frame {i}")
                sync, expected = sample(units[i], i)
                require(not packet.is_corrupt and packet.is_keyframe == sync and
                        bytes(packet) == expected, f"MOV payload or sync mismatch at frame {i}")
                idrs += sync
                packets += 1
            for frame in packet.decode():
                i = decoded
                require(i < count and not frame.is_corrupt and frame.pts == pts[i] and
                        (frame.width, frame.height) == (WIDTH, HEIGHT) and
                        frame.pict_type in (av.video.frame.PictureType.I, av.video.frame.PictureType.P),
                        f"bad decoded frame or reordering at frame {i}")
                digest = y_hash(frame)
                if digest in seen:
                    repeats.append(i)
                seen.add(digest)
                decoded += 1
    require(packets == decoded == count, "incomplete MOV decode")
    return {"encoded_samples": packets, "decoded_frames": decoded, "sync_samples": idrs,
            "distinct_y_images": len(seen), "repeated_y_indices_zero_based": repeats,
            "all_nal_payloads_match": True}


def hardware_proof(directory, report, capture, arrival_times):
    """Match the exported stream to both observations of one RX2 boot."""
    import runpy
    live = runpy.run_path(str(Path(__file__).with_name("venus-live-report.py")))["report"](directory)
    stage = live["stage"]
    arrival = report["arrival"]
    require(report["source_id"] in (1, 2, 3), "physical sensor required for hardware evidence")
    sensor, mode, size, chip = {
        1: ("IMX586", 0, "4000x3000", "0586"),
        2: ("IMX481", 0, "4656x2608", "0481"),
        3: ("S5K3T1", 1, "2592x1940", "3141"),
    }[report["source_id"]]
    checks = {
        "live": live["passed"] and live["encoding_tested"] and live["fps_measured"],
        "physical_source": 15 <= stage <= 20 and report["source_id"] == (stage-13)//2
                           and report["frames"] == (120 if stage % 2 else 1831),
        "different_images": report["distinct_y_images"] == report["frames"],
    }
    for sec, snapshot in live["captures"].items():
        bench = snapshot.get("benchmark", {})
        data = (directory / f"camera-{int(sec):03d}s/kernel.log").read_bytes()
        times = re.findall(rb"^venus-bench: start_us=\d+ first_us=(\d+) last_us=(\d+) eos_us=\d+$", data, re.M)
        checks[f"stream_{sec}s"] = (
            len(times) == 1 and tuple(map(int, times[0])) == (arrival["first_us"], arrival["last_us"])
            and bench.get("recording") is True
            and bench.get("bytes") == report["annex_b_bytes"]
            and bench.get("max_gap_ms") == arrival["max_gap_us"] / 1000
            and bench.get("fps") == ((report["frames"] - 1) * 1_000_000_000 // arrival["elapsed_us"]) / 1000
            and f"camera: session 1 start source=sensor sensor={sensor} mode={mode} size={size} ".encode() in data
            and f"sensor's chip ID: 0x{chip} (as Android expects)".encode() in data)
    # Use one complete log for correlation. Repeated snapshots show the
    # same GPU commands and must never be added together.
    queues = [int(x) for x in re.findall(rb"^tl: Q \d+ at (\d+):", data, re.M)
              if capture[0] <= int(x) <= arrival_times[-1]]
    gaps = [dict(frame=i + 1, capture_gap_us=capture[i]-capture[i-1],
                 output_gap_us=arrival_times[i]-arrival_times[i-1],
                 latency_us=arrival_times[i]-capture[i],
                 gpu_submits=sum(arrival_times[i-1] < t <= arrival_times[i] for t in queues))
            for i in range(1, len(capture)) if arrival_times[i]-arrival_times[i-1] > 50_000]
    waits = re.findall(rb"^venus-sensor: wait_vcl=(\d+) expired=(\d+)$", data, re.M)
    return dict(kernel_sha256=live["kernel_sha256"], stage=stage, checks=checks,
                logged_gpu_submits=len(queues), output_gaps_over_50ms=gaps,
                vcl_waits=int(waits[0][0]) if len(waits) == 1 else None,
                vcl_wait_expiries=int(waits[0][1]) if len(waits) == 1 else None,
                verified=all(checks.values()),
                stable_minute=all(checks.values()) and live["stable_minute"]
                              and report["steady_30fps_one_minute_or_more"])


def convert(directory):
    raw = (directory / "venus.raw").read_bytes()
    source, capture, arrival, units = parse(raw)
    latency = [end - start for start, end in zip(capture, arrival)]
    pts = [2 * (t - capture[0]) for t in capture]
    duration = intervals(pts)
    duration.append(int(median(duration)))
    require(max(duration) <= 0x7fffffff, "frame duration outside MOV muxer range")
    seconds = (pts[-1] + duration[-1]) / TICK.denominator
    report = {
        "source": SOURCES[source], "source_id": source, "width": WIDTH, "height": HEIGHT,
        "frames": len(units), "codec": "h264", "time_base": str(TICK),
        "duration_seconds": seconds, "last_duration_us": duration[-1] / 2,
        "capture": cadence(capture), "arrival": cadence(arrival),
        "latency_us": {"min": min(latency), "median": median(latency),
                       "p95": p95(latency), "max": max(latency)},
        "raw": {"bytes": len(raw), "sha256": hashlib.sha256(raw).hexdigest()},
        "annex_b_bytes": sum(map(len, units)),
    }
    report["steady_30fps_one_minute_or_more"] = all(
        report[key]["steady_30fps_one_minute_or_more"] for key in ("capture", "arrival"))
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        movie = Path(tmp) / "venus.mov"
        result = Path(tmp) / "venus-movie.json"
        mux(movie, units, pts, duration)
        report.update(verify(movie, units, pts, duration))
        with movie.open("rb") as f:
            report["movie"] = {"bytes": movie.stat().st_size,
                               "sha256": hashlib.file_digest(f, "sha256").hexdigest()}
        if (directory / "kit-manifest.json").exists():
            report["hardware"] = hardware_proof(directory, report, capture, arrival)
        report["passed"] = True
        result.write_text(json.dumps(report, indent=2) + "\n")
        movie.replace(directory / movie.name)
        result.replace(directory / result.name)
    return report


def self_test():
    """Generate an independent variable-rate fixture. Only the test uses an encoder."""
    enc = av.CodecContext.create("libx264", "w")
    enc.width, enc.height, enc.pix_fmt = WIDTH, HEIGHT, "yuv420p"
    enc.time_base = Fraction(1, 30)
    enc.options = {"preset": "ultrafast", "tune": "zerolatency",
                   "x264-params": "keyint=3:bframes=0:repeat-headers=1:annexb=1"}
    units = []
    for i, level in enumerate((16, 48, 80, 112, 112)):
        frame = av.VideoFrame(WIDTH, HEIGHT, "yuv420p")
        for j, plane in enumerate(frame.planes):
            plane.update(bytes([128 if j else level]) * plane.buffer_size)
        frame.pts = i
        units.extend(bytes(p) for p in enc.encode(frame))
    units.extend(bytes(p) for p in enc.encode(None))
    require(len(units) == 5, "unexpected fixture packet count")
    body = bytearray()
    for i, t in enumerate((0, 33333, 66667, 100000, 170000)):
        start = 10**12 + t
        body += RECORD.pack(len(units[i]), i, start, start + 3000 + 100 * i) + units[i]
    raw = HEADER.pack(b"VNSAVC01", WIDTH, HEIGHT, 5, 0, HEADER.size + len(body)) + body
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        (directory / "venus.raw").write_bytes(raw)
        r = convert(directory)
        require(r["decoded_frames"] == 5 and r["distinct_y_images"] == 4 and
                r["capture"]["max_gap_us"] == 70000 and r["arrival"]["max_gap_us"] == 70100 and
                r["last_duration_us"] == 33333.5 and r["duration_seconds"] == 0.2033335,
                "fixture timing or content mismatch")
        late = bytearray(raw)
        struct.pack_into("<Q", late, HEADER.size + 16, 10**12 + 999_999)
        for invalid in (raw[:-1], raw + b"\0", raw[:36] + bytes([1]) + raw[37:], late):
            try:
                parse(invalid)
            except ValueError:
                continue
            raise AssertionError("invalid input accepted")
    times = [i * US // 30 for i in range(1801)]
    require(cadence(times)["steady_30fps_one_minute_or_more"] and
            not cadence(times[:-1])["steady_30fps_one_minute_or_more"], "bad cadence bounds")
    print("venus-movie self-test passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session_dir", nargs="?", type=Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--require-stable", action="store_true",
                        help="fail without matching live evidence and a full minute at 30 fps on both timelines")
    args = parser.parse_args()
    if args.require_stable and (args.self_test or not args.session_dir):
        parser.error("--require-stable needs a captured hardware session")
    if args.self_test:
        self_test()
    elif args.session_dir:
        try:
            result = convert(args.session_dir)
            print(json.dumps(result, indent=2))
            if args.require_stable and not result.get("hardware", {}).get("stable_minute"):
                parser.exit(1, "venus-movie: stable one-minute hardware capture not verified\n")
        except (ValueError, OSError, av.FFmpegError, OverflowError) as error:
            parser.exit(1, f"venus-movie: {error}\n")
    else:
        parser.error("provide a session directory or --self-test")
