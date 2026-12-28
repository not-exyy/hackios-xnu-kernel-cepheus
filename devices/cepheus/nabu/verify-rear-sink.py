#!/usr/bin/env python3
"""Compare Camera's AVC sink milestones with the final MOV video sample table.

This verifies the logged subset, independently of the compressor's input
counter. Run rear-report.py separately for sensor and transfer provenance.
"""
import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct

CLIP = runpy.run_path(str(Path(__file__).with_name("camera-clip.py")))
box, boxes = CLIP["box"], CLIP["boxes"]
# The framebuffer reports one line in several writes. An entire writer
# record can start immediately after its counters ("... 0 pauseshakios").
# Keep the complete writer prefix, fields, end delimiter and MOV cross-check.
SINK = re.compile(rb"hakios: cameracaptured: movie sink video=(\d+) type=(0x[0-9a-fA-F]+) "
                  rb"bytes=(\d+) pts=(-?\d+)/(\d+)\r?$", re.M)


def milestones(directory):
    """Deduplicate overlapping snapshots without picking a preferred conflicting record."""
    records = {}
    paths = sorted(directory.glob("camera-*/kernel.log"))
    for name in ("movie-console.raw", "movie-final.raw", "venus-released.raw"):
        console = directory / name
        if console.is_file():
            paths.append(console)
    for path in paths:
        for index, codec, size, pts, scale in SINK.findall(path.read_bytes()):
            n = int(index)
            if int(codec, 16) != 0x61766331 or int(scale) == 0 or int(size) == 0:
                raise ValueError(f"Invalid AVC sink milestone {n}")
            value = (int(size), Fraction(int(pts), int(scale)))
            if records.setdefault(n, value) != value:
                raise ValueError(f"Conflicting sink records for sample {n}")
    return records


def video_tables(data):
    # Camera can leave stale sample tables inside mdat during a long
    # recording. Only descend from the final top-level movie atom.
    tracks = []
    for kind, lo, hi in boxes(data, *box(data, 0, len(data), b"moov")):
        if kind != b"trak":
            continue
        media = box(data, lo, hi, b"mdia")
        start, end = box(data, *media, b"hdlr")
        if end - start >= 12 and data[start + 8:start + 12] == b"vide":
            tracks.append(media)
    if len(tracks) != 1:
        raise ValueError("Expected one video track")
    media = tracks[0]
    start, end = box(data, *media, b"mdhd")
    offset = {0: 12, 1: 20}.get(data[start] if start < end else -1)
    if offset is None or start + offset + 4 > end:
        raise ValueError("Invalid media header")
    scale, = struct.unpack_from(">I", data, start + offset)
    if not scale:
        raise ValueError("Zero media timescale")
    tables = box(data, *box(data, *media, b"minf"), b"stbl")
    start, end = box(data, *tables, b"stsd")
    if (end - start < 16 or struct.unpack_from(">I", data, start + 4)[0] != 1
            or [tag for tag, _, _ in boxes(data, start + 8, end)] != [b"avc1"]):
        raise ValueError("Expected one avc1 sample description")
    return scale, tables


def timing(data, tables, tag, count, indices):
    """Read only the requested sample times, checking all run boundaries."""
    start, end = box(data, *tables, tag)
    if end - start < 8:
        raise ValueError(f"Truncated {tag!r}")
    version, runs = struct.unpack_from(">B3xI", data, start)
    if version > (1 if tag == b"ctts" else 0) or end - start != 8 + 8 * runs:
        raise ValueError(f"Invalid {tag!r} table")
    values = {}
    index, elapsed, pos = 1, 0, 0
    for offset in range(start + 8, end, 8):
        length, value = struct.unpack_from(">Ii" if version else ">II", data, offset)
        if not length or index + length > count + 1:
            raise ValueError(f"Invalid {tag!r} run length")
        while pos < len(indices) and indices[pos] < index + length:
            n = indices[pos]
            values[n] = elapsed + (n - index) * value if tag == b"stts" else value
            pos += 1
        if tag == b"stts":
            elapsed += length * value
        index += length
    if index != count + 1:
        raise ValueError(f"{tag!r} sample count differs from stsz")
    return values


def compare(data, records):
    scale, tables = video_tables(data)
    start, end = box(data, *tables, b"stsz")
    if end - start < 12:
        raise ValueError("Truncated stsz")
    flags, fixed, count = struct.unpack_from(">III", data, start)
    if flags or end - start != 12 + (0 if fixed else 4 * count):
        raise ValueError("Invalid stsz table")
    media_bytes = sum(hi - lo for kind, lo, hi in boxes(data, 0, len(data)) if kind == b"mdat")
    video_bytes = fixed * count if fixed else sum(
        size for size, in struct.iter_unpack(">I", memoryview(data)[start + 12:end]))
    if not video_bytes or video_bytes > media_bytes:
        raise ValueError("Video sample sizes exceed available media data or contain no bytes")
    # movie_render logs sample 1 and every sixtieth video sample. Require
    # every expected checkpoint and at least one relative timing comparison.
    indices = sorted(records)
    if count < 60:
        raise ValueError(f"Only {count} samples, cannot compare two AVC sink milestones")
    for n in indices:
        if not (1 <= n <= count and (n == 1 or n % 60 == 0)):
            raise ValueError(f"Unexpected AVC sink milestone {n} for {count} samples")
    # A snapshot can end before the last milestone. Give partial evidence
    # only for an unbroken prefix, and only after checking every entry.
    # An interior gap or missing clock origin is a different failure.
    if not indices:
        raise ValueError("No AVC sink milestones")
    for i in range(len(indices)):
        n = i * 60 if i else 1
        if indices[i] != n:
            raise ValueError(f"Missing AVC sink milestone {n} for {count} samples")
    pts = timing(data, tables, b"stts", count, indices)
    has_ctts = any(kind == b"ctts" for kind, _, _ in boxes(data, *tables))
    if has_ctts:
        offsets = timing(data, tables, b"ctts", count, indices)
        for n in indices:
            pts[n] += offsets[n]
    # The sink uses an absolute clock. When two timestamps are rounded
    # separately to the movie timescale their difference may move by one tick.
    worst = Fraction(0)
    for n in indices:
        size = fixed or struct.unpack_from(">I", data, start + 12 + 4 * (n - 1))[0]
        if records[n][0] != size:
            raise ValueError(f"AVC sample {n} size differs from stsz")
        error = abs((records[n][1] - records[1][1]) * scale - (pts[n] - pts[1]))
        if error > 1:
            raise ValueError(f"AVC sample {n} relative PTS differs by more than one media tick")
        worst = max(worst, error)
    missing = list(range(60 * len(indices), count + 1, 60))
    result = dict(verified=not missing, encoded_samples=count, matched_milestones=len(indices),
                  matched_indices=indices, samples_after_last_milestone=count - indices[-1],
                  media_timescale=scale, has_ctts=has_ctts, tolerance_ticks=1,
                  max_pts_error_ms=round(float(worst * 1000 / scale), 6) if len(indices) > 1 else None)
    if missing:
        result.update(incomplete_tail=True, expected_milestones=1 + count // 60,
                      last_matched_index=indices[-1], first_missing_index=missing[0],
                      last_expected_index=missing[-1], missing_indices=missing,
                      error=f"Missing trailing AVC sink milestones starting at sample {missing[0]}")
    return result


def verify(directory):
    data = (directory / "camera-recording.mov").read_bytes()
    result = compare(data, milestones(directory))
    result["sha256"] = hashlib.sha256(data).hexdigest()
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    try:
        report = verify(parser.parse_args().directory)
    except (OSError, ValueError, struct.error) as error:
        print(json.dumps(dict(verified=False, error=str(error))))
        raise SystemExit(1)
    print(json.dumps(report, indent=2))
    if not report["verified"]:
        raise SystemExit(1)
