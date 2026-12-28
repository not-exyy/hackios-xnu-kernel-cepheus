#!/usr/bin/env python3
"""Verify private-RAM NV12 copies alongside one software recording. No hardware claim."""
import argparse
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
REAR = runpy.run_path(str(HERE / 'rear-report.py'))
SAMPLE = re.compile(r"venus-input: sample=(\d+) 420v strides=(\d+),(\d+) bytes=(\d+) "
                    r"pack_us=(\d+) rows=(\d+)/1080 rc=(-?\d+) software=1$")


def samples(logs, skipped=None):
    frames = {}
    markers = {}
    for text in logs:
        # Startup events can lack a pixel buffer. Older builds logged
        # fourcc=0 there. Preserve their raw status, never count a copy.
        first = "AVC input=1 1280x720 codec=avc1 attached=1" in text
        second = "AVC input=2 1280x720 codec=avc1 attached=0" in text
        started = False
        for line in text.splitlines():
            if 'Camera: movie started' in line or 'movie sink video=' in line:
                started = True
            if 'venus-input: sample=' not in line:
                continue
            empty = re.search(r"venus-input: sample=([12]) (unsupported fourcc=0|no_image=1)$", line)
            if empty:
                seq = int(empty[1])
                if started or not first or (seq == 2 and (not second or 1 not in markers)):
                    raise ValueError(f"Unexpected missing image at sample {seq}")
                if seq in frames or markers.setdefault(seq, line) != line:
                    raise ValueError(f"Conflicting startup sample {seq}")
                if skipped is not None:
                    skipped[str(seq)] = line
                continue
            match = SAMPLE.search(line)
            if not match:
                raise ValueError(f'Unsupported or malformed camera input event: {line[:160]}')
            seq, y, uv, size, us, rows, rc = map(int, match.groups())
            if seq in markers:
                raise ValueError(f"Conflicting startup sample {seq}")
            if not (seq > 0 and rows == 1080 and rc == 0 and size == 1417216 and
                    1280 <= y <= 16384 and 1280 <= uv <= 16384):
                raise ValueError(f'Invalid Venus NV12 at sample {seq}')
            frame = dict(seq=seq, y_stride=y, uv_stride=uv, packed_bytes=size, matched_rows=rows, us=us)
            if frames.setdefault(seq, frame) != frame:
                raise ValueError(f'Conflicting sample {seq} in snapshots')
    return [frames[n] for n in sorted(frames)]


def verify(folder):
    manifest = json.loads((folder / "kit-manifest.json").read_text())
    if manifest.get("venus_probe") is not True:
        raise ValueError("Not a Venus diagnostic")
    movie = REAR["collect"](folder)
    if not movie.get("movie_lens"):
        raise ValueError("Unverified recording")
    paths = sorted(folder.glob('camera-*/kernel.log'))
    if (folder / 'movie-final.raw').is_file():
        paths.append(folder / 'movie-final.raw')
    skipped = {}
    measured = samples((p.read_bytes().replace(b'\0', b'').decode(errors='replace') for p in paths), skipped)
    if len(measured) < 2:
        raise ValueError("Insufficient sampled NV12 inputs")
    return dict(movie_lens=movie["movie_lens"], hardware_encoded=False, encoder="software",
                skipped=skipped, compared_rows=sum(s["matched_rows"] for s in measured), copies=measured)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("folder", type=Path)
    try:
        print(json.dumps(verify(cli.parse_args().folder), indent=2))
    except (ValueError, KeyError, OSError) as exc:
        print(json.dumps(dict(error=str(exc), hardware_encoded=False)))
        raise SystemExit(1)
