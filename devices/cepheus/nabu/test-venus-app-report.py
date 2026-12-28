#!/usr/bin/env python3
"""Offline stage-21 regression with the IMX586 diagnostic and the apphw1 control.

The positive fixture simulates app logs against the real imxlong3 video, HFI
counters and decoder measurements. All transformed data stays in a temporary
directory. This is a parser test, never evidence of a Camera.app hardware run.
"""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy
import struct
import tempfile
from unittest import TestCase

HERE = Path(__file__).resolve().parent
API = runpy.run_path(str(HERE / "venus-app-report.py"))
TEST = TestCase()


def fixture(out, diag, control):
    raw = (diag / "venus.raw").read_bytes()
    mov = bytearray((diag / "venus.mov").read_bytes())
    proof = json.loads((diag / "venus-avfoundation.json").read_bytes())
    log = (diag / "camera-124s/kernel.log").read_text(errors="replace")
    profile = (control / "camera-080s/kernel.log").read_text(errors="replace")
    lines = [s for s in profile.splitlines() if s.startswith(("venus-live: stage=", "venus-app:"))]
    lines += ["venus-app: marker action=1 start=1 stop=0 video=1 movie=0 avc720=1 decided=0",
              "venus-app: first armed=1 avc720=1 busy=0 pixel=0x34323076 size=1280x720",
              "venus-app: start 1280x720 avc1", "venus-app: open pid=137 error=0"]

    # The diagnostic MOV has a single contiguous video mdat. Remove the
    # in-band SPS/PPS from each IDR to match the client's avc1 output.
    # Compact within each chunk, preserving its offset and all timing tables.
    sink = API["SINK"]
    _, tables = sink["video_tables"](mov)
    sizes, _ = sink["box"](mov, *tables, b"stsz")
    lo, hi = sink["box"](mov, *tables, b"stco")
    chunks = {x for x, in struct.iter_unpack(">I", mov[lo+8:hi])}
    src, end = sink["box"](mov, 0, len(mov), b"mdat")
    pos = 32
    for n in range(1, 1832):
        size, index, pts, arrival = struct.unpack_from("<IIQQ", raw, pos)
        pos += 24
        assert index == n-1
        entry = sizes + 12 + 4*index
        old, = struct.unpack_from(">I", mov, entry)
        if src in chunks:
            dst = src
        skip = 25 if raw[pos+4] == 0x67 else 0
        new = old - skip
        assert mov[src+skip+4:src+old] == raw[pos+skip+4:pos+size].rstrip(b"\0")
        mov[dst:dst+new] = mov[src+skip:src+old]
        struct.pack_into(">I", mov, entry, new)
        src, dst, pos = src+old, dst+new, pos+size
        if n == 1 or n % 120 == 0:
            lines.append(f"venus-app: encoded={n} bytes={size} arrival={arrival}")
        if n == 1:
            lines.append(re.search(r"^venus-bench: first VCL .*", log, re.M)[0])
        if n == 1 or n % 60 == 0:
            row = f"bytes={new} pts={pts}/1000000"
            lines += [f"venus-app: video={n} {row}", f"hakios: cameracaptured: movie sink video={n} type=0x61766331 {row}"]
    assert src == end and pos == len(raw)
    lines += ["venus-app: marker action=1 start=0 stop=1 video=0 movie=0 avc720=1 decided=1",
              "venus-app: close frames=1831 reason=stop"]
    lines += re.findall(r"^venus-bench: (?:sent|start_us|bytes)=.*", log, re.M)
    lines.append("venus-app: peak=" + re.search(r"^venus-pace: samples=1831 peak=(\d+)", log, re.M)[1])
    lines += re.findall(r"^venus-(?:avc: closed|live: detached)=.*", log, re.M)
    path = out / "camera-268s/kernel.log"
    path.parent.mkdir()
    path.write_text("\n".join(lines) + "\n")
    (out / "venus-released.raw").write_text("venus-app: released=1 frames=1831\n")
    (out / "kit-manifest.json").write_bytes((control / "kit-manifest.json").read_bytes())
    app = json.loads((control / "camera-app-proof.json").read_bytes())
    digest = sha256(mov).hexdigest()
    app["movie_export"] = dict(expected_bytes=len(mov), device_sha256=digest)
    proof["file"] = dict(bytes=len(mov), sha256=digest)
    (out / "camera-app-proof.json").write_text(json.dumps(app))
    (out / "camera-video-proof.json").write_text(json.dumps(proof))
    (out / "camera-recording.mov").write_bytes(mov)
    return path, mov, tables


def test(root):
    diag = root / "mi9-camera-venus-imxlong3-20261227"
    control = root / "mi9-camera-venus-apphw1-20261227"
    # Check the real snapshots directly, even if the movie was never exported.
    with TEST.assertRaisesRegex(ValueError, "(?i)software|fallback"):
        API["observations"](control)
    with tempfile.TemporaryDirectory() as work:
        out = Path(work)
        path, movie, tables = fixture(out, diag, control)
        result = API["report"](out)
        assert result["passed"] and result["hardware_encoded"] and result["frames"] == 1831
        assert result["idr"] == 62 and result["hfi"]["annex_b_bytes"] == 30546544
        assert result["hottest_c"] == 57.9 and result["cadence"]["steady_30fps_one_minute_or_more"]
        log = path.read_text()
        merged = "hakios: camera: stream: movie VideoRvenus-app: peak=579\necordingInProgress = <CFBoolean 0x1>"
        path.write_text(log.replace("venus-app: peak=579", merged))
        assert API["report"](out) == result
        milestone = "venus-app: video=60 "
        prefixed = ("MiniIOMobileFramebuffer: from one frame to the next: 0 times under 10 ms, 0 under 18, "
                    "0 under 26, 0 under 35, 70 longer (the longest 89 ms); half under 44 ms, "
                    "95 in 100 under 65 ms; 11 pauses" + milestone)
        path.write_text(log.replace(milestone, prefixed))
        assert API["report"](out) == result
        for bad in (prefixed + "bytes=0 ", prefixed.replace("11 pauses", "unrelated")):
            path.write_text(log.replace(milestone, bad))
            with TEST.assertRaises(ValueError):
                API["report"](out)
        for before, after in (("armed=1", "armed=0"), ("peak=579", "peak=700"),
                              ("encoded=120 ", "encoded=121 "), ("received=1831", "received=1830"),
                              ("bytes=30546544", "bytes=30546528"), ("complete=1", "complete=0"),
                              ("reason=stop", "reason=fallback"), ("video=60 bytes=", "video=60 bytes=9"),
                              ("venus-app: start", "venus-app: fallback rc=16\nvenus-app: start")):
            assert before in log
            path.write_text(log.replace(before, after))
            with TEST.assertRaises(ValueError, msg=before):
                API["report"](out)
        path.write_text(log)
        # Check both transport corruption and a changed SPS independently.
        movie[movie.index(b"avcC")+13] ^= 1
        (out / "camera-recording.mov").write_bytes(movie)
        with TEST.assertRaises(ValueError):
            API["report"](out)
        with TEST.assertRaisesRegex(ValueError, "SPS|PPS"):
            API["pictures"](movie, tables, 1831)
    print("Synthetic Camera replay passed: 1831 IMX586 samples, 62 IDR. Rejected apphw1 and damaged evidence.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("root", nargs="?", type=Path, default=HERE.parents[2] / "build/cepheus-nabu")
    test(cli.parse_args().root)
