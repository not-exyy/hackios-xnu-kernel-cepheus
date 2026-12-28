#!/usr/bin/env python3
r"""Check newly taken Camera photos and movies in two offline Mi 9 var_store dumps.

python3 camera-gallery-proof.py --before backup/archive-1.bin --after after/archive-0.bin \
    --capture-log record/kernel.log --reboot-log next-boot/kernel.log \
    --export new-captures > gallery.json

Each dump starts at a single slot's RDWVAR header, including the 4096-byte
header block. Only new DCIM camera paths are decoded. macOS sips and the
existing AVFoundation verifier are used. SQLite reads a disposable copy
with the saved WAL. No device I/O. A supplied log must show the expected
generation loading and camera-media.c witnessing every original in RAM.
Inspect the Photos screen separately to confirm display/playback.
"""
import argparse
from contextlib import closing
import hashlib
import json
import mmap
from pathlib import Path
import re
import runpy
import sqlite3
import struct
import subprocess
import tempfile
import zlib


HERE = Path(__file__).resolve().parent
VAR = runpy.run_path(str(HERE.parent / "ufs_var.py"))
HEADER, BLOCK = VAR["HEADER"], VAR["BLOCK"]
ENTRY = struct.Struct("<8IqQ")  # init/var_store.c, struct entry, head version 1
MEDIA = b"mobile/Media/"
DB = MEDIA + b"PhotoData/Photos.sqlite"
CAMERA = re.compile(rb"mobile/Media/DCIM/[0-9]{3}APPLE/IMG_[0-9]{4,}\.(?:HEIC|HEIF|JPEG|JPG|MOV)", re.I)


def slot(data):
    """Validate a whole archived generation. Index byte ranges without unpacking a tree."""
    if len(data) < BLOCK:
        raise ValueError("Incomplete var_store header")
    magic, version, index, gen, size, count, epoch, crc, head_crc = HEADER.unpack_from(data)
    if (magic != b"RDWVAR\0\0" or version != 1 or index > 1 or not gen or not count
            or not 0 < size <= VAR["SLOT_BYTES"] - BLOCK
            or zlib.crc32(data[:HEADER.size - 4] + bytes(4)) != head_crc):
        raise ValueError("Invalid var_store header")
    end = BLOCK + size
    if (len(data) not in (end, (end + BLOCK - 1) & -BLOCK)
            or zlib.crc32(memoryview(data)[BLOCK:end]) != crc):
        raise ValueError("Incomplete or corrupt var_store archive")
    pos, files = BLOCK, {}
    for _ in range(count):
        if pos + ENTRY.size > end:
            raise ValueError("Missing var_store entry")
        kind, _, _, _, _, length, attrs, _, _, n = ENTRY.unpack_from(data, pos)
        pos += ENTRY.size
        if not (1 <= kind <= 5 and 0 < length < 1024 and attrs <= 4096 and pos + length <= end):
            raise ValueError("Invalid var_store entry")
        name = data[pos:pos + length]
        pos += length
        for _ in range(attrs):
            if pos + 8 > end:
                raise ValueError("Missing var_store xattr")
            k, v = struct.unpack_from("<II", data, pos)
            pos += 8 + k + v
        if pos + n > end or (kind in (1, 5) and n) or (kind in (3, 4) and n >= 1024):
            raise ValueError("Invalid var_store payload")
        if name.startswith(MEDIA) and kind in (2, 4):
            if name in files:
                raise ValueError("Duplicate Media entry")
            # A hardlink holds a previous relative name, never a host path.
            files[name] = (pos, n) if kind == 2 else files.get(data[pos:pos + n])
        pos = (pos + n + 7) & ~7
    if pos != end:
        raise ValueError("var_store entry count/size mismatch")
    info = dict(slot=index, generation=gen, entries=count, bytes=size, epoch=epoch, crc32=f"{crc:08x}")
    return info, {k: v for k, v in files.items() if CAMERA.fullmatch(k) or k in (DB, DB + b"-wal")}


def copy_file(data, span, path):
    if span is None:
        raise ValueError("Media hardlink missing its source in Media")
    pos, n = span
    with path.open("xb") as out:
        out.write(memoryview(data)[pos:pos + n])


def photos(data, files, new, temp):
    """Use only the requested ZASSET rows. SQLite rebuilds the WAL index itself."""
    if DB not in files:
        return {"error": "Missing PhotoData/Photos.sqlite"}, {}
    db = temp / "Photos.sqlite"
    for suffix in (b"", b"-wal"):
        if DB + suffix in files:
            copy_file(data, files[DB + suffix], db.with_name(db.name + suffix.decode()))
    meta = dict(wal_bytes=files.get(DB + b"-wal", (0, 0))[1])
    matches = {}
    with closing(sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)) as conn:
        conn.execute("PRAGMA query_only=ON")
        conn.execute("PRAGMA trusted_schema=OFF")
        meta["quick_check"] = conn.execute("PRAGMA quick_check(1)").fetchone() == ("ok",)
        if not meta["quick_check"]:
            return meta, matches
        for table in ("ZASSET", "ZGENERICASSET"):
            cols = {row[1].upper() for row in conn.execute(f"PRAGMA table_info({table})")}
            if {"ZFILENAME", "ZDIRECTORY", "ZKIND", "ZTRASHEDSTATE", "ZHIDDEN"} <= cols:
                break
        else:
            return dict(meta, error="No matching Photos asset schema"), matches
        meta["table"] = table
        extra = {row[1].upper() for row in conn.execute("PRAGMA table_info(ZADDITIONALASSETATTRIBUTES)")}
        have_size = "Z_PK" in cols and {"ZASSET", "ZORIGINALFILESIZE"} <= extra
        if have_size:
            size_sql = (", (SELECT ZORIGINALFILESIZE FROM ZADDITIONALASSETATTRIBUTES "
                        f"WHERE ZASSET={table}.Z_PK)")
        else:
            size_sql = ", NULL"
        for name in new:
            directory, filename = name[len(MEDIA):].decode("ascii").rsplit("/", 1)
            rows = conn.execute(f"SELECT ZKIND, ZTRASHEDSTATE, ZHIDDEN{size_sql} FROM {table} "
                                "WHERE ZDIRECTORY=? AND ZFILENAME=? LIMIT 2", (directory, filename)).fetchall()
            kind = int(filename.upper().endswith(".MOV"))
            indexed = len(rows) == 1 and rows[0][:3] == (kind, 0, 0)
            matches[name] = dict(indexed=indexed, original_bytes=rows[0][3] if indexed else None)
    return meta, matches


def decoded_photo(path, temp):
    # Force rasterization rather than relying on a filename or EXIF dimensions.
    raster = temp / "decoded.png"
    subprocess.run(["/usr/bin/sips", "-s", "format", "png", path, "--out", raster],
                   check=True, capture_output=True)
    with raster.open("rb") as f:
        header = f.read(24)
    raster.unlink()
    if not header.startswith(b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR"):
        raise ValueError("Photo did not decode")
    w, h = struct.unpack(">II", header[16:])
    return dict(width=w, height=h, decoded=w > 0 and h > 0)


def decoded_movie(path, temp):
    verifier = temp / "verify-camera-clip"
    if not verifier.exists():
        subprocess.run(["xcrun", "swiftc", "-O", "-parse-as-library", HERE / "verify-camera-clip.swift",
                        "-o", verifier], check=True)
    report = json.loads(subprocess.run([verifier, path], check=True, capture_output=True).stdout)
    keys = ("codec", "width", "height", "duration_seconds", "decoded_frames", "encoded_samples",
            "decoded_fps", "audio_tracks", "audio_verified", "audio_signal_verified", "audio_timeline_verified")
    result = {k: report.get(k) for k in keys}
    result["decoded"] = report["decoded_frames"] > 0 and report["decoded_frames"] == report.get("encoded_samples")
    result["audio_pcm"] = [
        {key: track[key] for key in ("sample_rate_hz", "channel_count", "decoded_frames", "duration_seconds", "channels")}
        for track in report["audio_pcm_tracks"]
    ]
    return result


def reboot_loaded(log, info):
    wanted = ("var_store: slot {slot}: generation {generation} of {epoch} seconds, "
              "{entries} entries, {bytes} bytes").format(**info)
    rejected = ("is good after all", "nothing good in the store", "the archive read differently",
                "files did not fit", "entries left out")
    records = re.findall(r"var_store: [^\r\n]+", log)
    loaded = [r for r in records if re.match(r"var_store: slot \d+: generation \d+ of ", r)]
    return (loaded == [wanted] and not any(s in r for r in records for s in rejected)
            and any(re.fullmatch(r"var_store: \d+ directories, \d+ files \(\d+ bytes\), \d+ links back in /private/var", r)
                    for r in records[records.index(wanted) + 1:]))


def check_log(path, info, assets, prefix):
    if path is None:
        return {prefix + "_loaded": None, prefix + "_hashes_match": None}
    text = path.read_text(errors="replace")
    observed = {}
    for name, size, digest in re.findall(
            r"camera-store: [0-9]+s original (IMG_[0-9]+\.[A-Za-z]+) ([0-9]+) ([0-9a-f]{64})\r?$", text, re.M):
        observed.setdefault(name, set()).add((int(size), digest))
    # camera-media.c reports only basenames. A same-name pair in different
    # folders cannot be attributed unambiguously, even with equal digests.
    names = [Path(asset["path"]).name for asset in assets]
    key = prefix + "_hash_matches"
    for name, item in zip(names, assets):
        item[key] = names.count(name) == 1 and observed.get(name) == {(item["bytes"], item["sha256"])}
    return {prefix + "_loaded": reboot_loaded(text, info),
            prefix + "_hashes_match": bool(assets) and all(item[key] for item in assets)}


def compare(before, after, reboot_log=None, export=None, capture_log=None):
    with before.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
        prior, old = slot(data)
    with after.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data, \
            tempfile.TemporaryDirectory(prefix="mi9-gallery-") as tmp:
        temp = Path(tmp)
        later, files = slot(data)
        if later["generation"] <= prior["generation"]:
            raise ValueError("Expected a newer var_store generation")
        # A renamed extension (case only) or a hardlink to an existing
        # original does not constitute a newly captured photo or movie.
        existing = {name.lower() for name in old}
        retained = {span for name, span in files.items() if name.lower() in existing and span is not None}
        new = sorted(name for name, span in files.items()
                     if CAMERA.fullmatch(name) and name.lower() not in existing and span not in retained)
        db, matches = photos(data, files, new, temp)
        assets = []
        if export:
            export.mkdir(mode=0o700)
        for name in new:
            relative = name[len(MEDIA):].decode("ascii")
            movie = relative.upper().endswith(".MOV")
            item = dict(path=relative, kind="movie" if movie else "photo", **matches.get(name, {"indexed": False}))
            assets.append(item)
            # Never export a hidden, deleted or unindexed file. Keep DCIM
            # folder numbers distinct. Only allowlisted relative names reach disk.
            path = (export if export and item["indexed"] else temp) / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            copy_file(data, files[name], path)
            pos, n = files[name]
            item.update(bytes=n, sha256=hashlib.sha256(memoryview(data)[pos:pos + n]).hexdigest())
            try:
                item.update((decoded_movie if movie else decoded_photo)(path, temp))
            except (subprocess.CalledProcessError, ValueError):
                item.update(decoded=False, error="Movie decode failed (minimum two seconds)" if movie else "Photo decode failed")
            item["verified"] = (item["decoded"] and item["indexed"] and item.get("original_bytes") in (None, 0, n)
                                and (not movie or item.get("audio_verified") is True))
        both = {a["kind"] for a in assets} == {"photo", "movie"}
        checked = both and all(a["verified"] for a in assets)
        evidence = check_log(capture_log, prior, assets, "capture")
        evidence.update(check_log(reboot_log, later, assets, "reboot"))
        return dict(before=prior, after=later, photos_database=db, new_assets=assets, archive_verified=checked,
                    photos_ui_verified=None, **evidence)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--before", required=True, type=Path)
    parser.add_argument("--after", required=True, type=Path)
    parser.add_argument("--capture-log", type=Path, help="kernel.log from the boot taking the photo and movie")
    parser.add_argument("--reboot-log", type=Path, help="kernel.log from the next boot restoring those originals")
    parser.add_argument("--export", type=Path, help="new directory for new, indexed, visible DCIM files only")
    args = parser.parse_args()
    try:
        result = compare(**vars(args))
    except (ValueError, OSError, sqlite3.Error) as exc:
        result = dict(archive_verified=False, error=str(exc))
    print(json.dumps(result, indent=2))
    checks = ("capture_loaded", "capture_hashes_match", "reboot_loaded", "reboot_hashes_match")
    return 0 if result["archive_verified"] and all(result.get(k) is not False for k in checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
