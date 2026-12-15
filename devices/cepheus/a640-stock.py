#!/usr/bin/env python3
"""Inspect the pinned Mi 9 recovery OTA offline. Only the output directory is written."""
import argparse
import hashlib
import http.client
import json
import shutil
import struct
import subprocess
import tempfile
import time
import urllib.request
import zipfile
import zlib
from pathlib import Path

MANIFEST = Path(__file__).with_name("a640-stock.json")
BLOCK = 4096


def sha256(path):
    with path.open("rb") as src:
        return hashlib.file_digest(src, "sha256").hexdigest()


def download_member(out, rom, member):
    """Read one ZIP member by verified HTTP ranges without fetching system.new.dat.br."""
    decoder = zlib.decompressobj(-15) if member["compression"] == 8 else None
    first = member["data_offset"]
    limit = first + member["compressed_bytes"]
    for start in range(first, limit, 8 << 20):
        end = min(limit, start + (8 << 20)) - 1
        req = urllib.request.Request(
            f'{rom["url"]}?part={start}-{end + 1}',
            headers={"Range": f"bytes={start}-{end}", "Accept-Encoding": "identity"},
        )
        for attempt in range(3):
            try:
                with urllib.request.urlopen(req, timeout=90) as response:
                    expected = f'bytes {start}-{end}/{rom["bytes"]}'
                    if response.status != 206 or response.headers.get("Content-Range") != expected:
                        raise ValueError("CDN did not return the requested byte range")
                    data = response.read(end - start + 2)
                    if len(data) != end - start + 1:
                        raise OSError("Incomplete range")
                break
            except (OSError, http.client.IncompleteRead):
                if attempt == 2:
                    raise
                time.sleep(2 ** attempt)
        out.write(decoder.decompress(data) if decoder else data)
    if decoder and not decoder.eof:
        raise ValueError("Incomplete deflate stream")


def get_inputs(directory, rom, archive, online):
    for member in rom["members"]:
        name = member["path"]
        target = directory / Path(name).name
        if not target.exists():
            if archive is None and not online:
                raise ValueError(f"Supply --zip or --download for {name}")
            with tempfile.NamedTemporaryFile(dir=directory, delete=False) as out:
                tmp = Path(out.name)
                try:
                    if archive is None:
                        download_member(out, rom, member)
                    else:
                        with zipfile.ZipFile(archive) as z, z.open(name) as src:
                            shutil.copyfileobj(src, out, 1 << 20)
                    out.flush()
                    if tmp.stat().st_size != member["bytes"] or sha256(tmp) != member["sha256"]:
                        raise ValueError(f"ROM member hash/size mismatch: {name}")
                    tmp.replace(target)
                finally:
                    tmp.unlink(missing_ok=True)
        elif target.stat().st_size != member["bytes"] or sha256(target) != member["sha256"]:
            raise ValueError(f"Cached member hash/size mismatch: {name}")


def reconstruct_vendor(directory, image):
    import brotli

    lines = (directory / "vendor.transfer.list").read_text().splitlines()
    if lines[0] != "4":
        raise ValueError("Unsupported Android transfer list version")
    spans = []
    maximum = 0
    for line in lines[4:]:
        command, ranges = line.split()
        count, *points = map(int, ranges.split(","))
        if command not in {"new", "erase", "zero"} or count != len(points) or count % 2:
            raise ValueError(f"Unexpected transfer: {line}")
        for lo, hi in zip(points[::2], points[1::2]):
            if not 0 <= lo < hi:
                raise ValueError("Invalid block range")
            maximum = max(maximum, hi)
            if command == "new":
                spans.append((lo, hi))

    # A fresh sparse file provides zeroes for erase/zero and unwritten ranges.
    with image.open("wb") as out, (directory / "vendor.new.dat.br").open("rb") as src:
        out.truncate(maximum * BLOCK)
        spans = iter(spans)
        remaining = 0
        decoder = brotli.Decompressor()
        while chunk := src.read(1 << 16):
            data = memoryview(decoder.process(chunk))
            while data:
                if not remaining:
                    lo, hi = next(spans)
                    out.seek(lo * BLOCK)
                    remaining = (hi - lo) * BLOCK
                length = min(len(data), remaining)
                out.write(data[:length])
                remaining -= length
                data = data[length:]
        if not decoder.is_finished() or remaining or next(spans, None) is not None:
            raise ValueError("Incomplete vendor transfer")


def inspect_versions(firmware):
    sqe = (firmware / "a630_sqe.fw").read_bytes()
    gmu = (firmware / "a640_gmu.bin").read_bytes()
    blocks = []
    core_version = None
    pos = 0
    while pos < len(gmu):
        addr, size, _, _ = struct.unpack_from("<4I", gmu, pos)
        pos += 16
        if size > len(gmu) - pos:
            raise ValueError("Truncated GMU block")
        blocks.append({"address": hex(addr), "bytes": size})
        # GMU_CORE_FW_VERSION maps to DTCM + (0x2bf8 - 0x1c00) * 4.
        if addr <= 0x43fe0 and 0x43fe0 + 4 <= addr + size:
            core_version, = struct.unpack_from("<I", gmu, pos + 0x43fe0 - addr)
        pos += size

    zap = {ext: (firmware / ("a640_zap." + ext)).read_bytes()
           for ext in ("mdt", "elf", "b00", "b01", "b02")}
    if zap["mdt"] != zap["b00"] + zap["b01"]:
        raise ValueError("MDT does not match split header and hash segment")
    header = struct.unpack_from("<16sHHIIIIIHHHHHH", zap["elf"])
    if header[0][:6] != b"\x7fELF\x01\x01" or header[9:11] != (32, 3):
        raise ValueError("Unexpected ZAP ELF32 program headers")
    for index in range(3):
        segment = zap[f"b{index:02d}"]
        _, offset, _, _, size, _, _, _ = struct.unpack_from("<8I", zap["elf"], header[5] + 32 * index)
        if len(segment) != size or segment != zap["elf"][offset:offset + size]:
            raise ValueError(f"ZAP program header {index} does not match split segment")
    for name, offset in (("b00", 168), ("b02", 264)):
        if hashlib.sha384(zap[name]).digest() != zap["b01"][offset:offset + 48]:
            raise ValueError("ZAP segment SHA-384 disagrees with hash table")
    if core_version is None:
        raise ValueError("Missing GMU core firmware version")
    return {
        "sqe_kgsl_version_word": hex(struct.unpack_from("<I", sqe, 4)[0]),
        "gmu_core_version_word": hex(core_version),
        "gmu_core_major_minor_step": [core_version >> 28, (core_version >> 16) & 0xfff, core_version & 0xffff],
        "gmu_blocks": blocks,
        "zap_split_matches_elf_mdt_and_sha384_table": True,
    }


def inspect(directory, manifest):
    result = {}
    device_tree = manifest["device_tree"]
    for spec in device_tree["inputs"]:
        with (directory / spec["member"]).open("rb") as src:
            src.seek(spec["offset"])
            data = src.read(spec["bytes"])
        if hashlib.sha256(data).hexdigest() != spec["sha256"]:
            raise ValueError(f'DTB mismatch: {spec["output"]}')
        (directory / spec["output"]).write_bytes(data)
    merged = directory / "cepheus-v2.dtb"
    subprocess.run(["fdtoverlay", "-i", directory / "sm8150-v2.dtb",
                    "-o", merged, directory / "cepheus-overlay.dtb"], check=True)
    for prop in device_tree["properties"]:
        value = subprocess.check_output(["fdtget", "-t", prop["type"], merged,
                                        prop["node"], prop["key"]], text=True).strip()
        if value != prop["value"]:
            raise ValueError(f'Device tree mismatch for {prop["node"]}/{prop["key"]}: {value}')
    result["merged_dtb_sha256"] = sha256(merged)

    firmware = directory / "firmware"
    firmware.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        vendor = Path(tmp) / "vendor.img"
        reconstruct_vendor(directory, vendor)
        for entry in manifest["firmware"]:
            data = subprocess.check_output(["7zz", "x", "-so", str(vendor), entry["path"]])
            digest = hashlib.sha256(data).hexdigest()
            if len(data) != entry["bytes"] or digest != entry["sha256"]:
                raise ValueError(f'Firmware mismatch: {entry["path"]}')
            (firmware / Path(entry["path"]).name).write_bytes(data)
            result[entry["path"]] = digest
    result["inspection"] = inspect_versions(firmware)
    if result["inspection"] != manifest["inspection"]:
        raise ValueError("Firmware structure differs from reference")
    print(json.dumps(result, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="Local work directory for extracted ROM members")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--zip", type=Path, help="Local MIUI recovery ZIP")
    group.add_argument("--download", action="store_true", help="Read selected ZIP members from Xiaomi CDN")
    args = parser.parse_args()
    manifest = json.loads(MANIFEST.read_text())
    args.directory.mkdir(exist_ok=True, parents=True)
    get_inputs(args.directory, manifest["rom"], args.zip, args.download)
    inspect(args.directory, manifest)


if __name__ == "__main__":
    main()
