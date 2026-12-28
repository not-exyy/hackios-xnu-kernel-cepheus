#!/usr/bin/env python3
"""Stage WCN3990 files from a local Mi 9 BTFM image in a separate RAM root."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import tempfile

TOP = Path(__file__).resolve().parents[3]
BTFM = TOP / "firmware/ios27-24B156/BTFM-cepheus-12.5.1.0.bin"
DIGEST = "ffa7659716da9d6c775c67a21a6bbda80467a59ff3e69062d9e42f8389a9f82c"
OUT = TOP / "build/cepheus-nabu"
ROMS = {"11": 0x101, "20": 0x200, "21": 0x201}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def extract(image):
    if sha(image) != DIGEST:
        raise ValueError("Expected the BTFM image from cepheus MIUI 12.5.1.0 RFAMIXM")
    # Xiaomi's truncated FAT16 volume. Only follow the IMAGE directory and
    # the six known short filenames. Never mount or write the partition.
    sector, spc, reserved, fats, entries = struct.unpack_from("<HBHBH", image, 11)
    fat_size, = struct.unpack_from("<H", image, 22)
    fat = reserved * sector
    root = fat + fats * fat_size * sector
    first = root + entries * 32
    cluster_size = sector * spc

    def files(start, end):
        for pos in range(start, end, 32):
            if image[pos] == 0:
                return
            if image[pos] != 0xe5 and image[pos+11] != 15:
                yield image[pos:pos+11], struct.unpack_from("<HI", image, pos + 26)

    if dict(files(root, first)).get(b"IMAGE      ") != (2, 0):
        raise ValueError("No BTFM IMAGE directory")
    directory = dict(files(first, first + cluster_size))

    def read(name):
        cluster, length = directory[name.encode("ascii")]
        data = bytearray()
        seen = set()
        while len(data) < length:
            at = first + (cluster - 2) * cluster_size
            count = min(cluster_size, length - len(data))
            if cluster < 2 or cluster in seen or at + count > len(image):
                raise ValueError(f"Bad FAT chain for {name}")
            seen.add(cluster)
            data.extend(image[at:at + count])
            cluster, = struct.unpack_from("<H", image, fat + 2 * cluster)
        if cluster < 0xfff8:
            raise ValueError(f"Unterminated FAT chain for {name}")
        return bytes(data)

    result = {}
    for suffix, rom in ROMS.items():
        patch, nvm = read(f"CRBTFW{suffix}TLV"), read(f"CRNV{suffix}  BIN")
        if patch[0] != 1 or struct.unpack_from("<HH", patch, 16) != (10, rom) or nvm[0] != 4:
            raise ValueError(f"Wrong product, ROM or NVM for {suffix}")
        result[f"/fw/crbtfw{suffix}.tlv"] = patch
        result[f"/fw/crnv{suffix}.bin"] = nvm
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--btfm", type=Path, default=BTFM)
    parser.add_argument("--out", type=Path, default=OUT)
    args = parser.parse_args()
    files = extract(args.btfm.read_bytes())
    profile = json.loads((TOP / "devices/cepheus/a640/metal-run-openduet-080.json").read_text())
    seed = TOP / profile["kit"]
    manifest = (seed / "manifest.json").read_bytes()
    if sha(manifest) != profile["manifest_sha256"]:
        raise ValueError("OpenDuet reference manifest changed")
    old = seed / "root.apfs"
    source = json.loads(manifest)["files"]["root.apfs"]["sha256"]
    if sha(old.read_bytes()) != source:
        raise ValueError("OpenDuet reference root changed")
    out = args.out.resolve()
    if out == seed.resolve() or seed.resolve() in out.parents:
        raise ValueError("Refusing to edit the reference kit")
    out.mkdir(parents=True, exist_ok=True)
    api = runpy.run_path(str(TOP / "devices/cepheus/prepare-clock-root.py"))
    entries = api["read_root"](old)
    for path, data in files.items():
        if path in entries:
            raise ValueError(f"Unexpected existing file {path}")
        entries[path] = api["Entry"](0o100644, 0, 0, data)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        temp = Path(tmp)
        root = temp / "root.apfs"
        api["write_root"](entries, temp, root)
        if api["read_root"](root) != entries:
            raise ValueError("RAM root readback mismatch")
        report = {"btfm_sha256": DIGEST, "source_sha256": source, "root_sha256": sha(root.read_bytes()),
                  "entries": len(entries), "added": {k: sha(v) for k, v in files.items()}}
        (temp / "bt-root.json").write_text(json.dumps(report, indent=2) + "\n")
        for name in ("root.apfs", "bt-root.json"):
            (temp / name).replace(out / name)
    print(f"{out}/root.apfs: {len(entries)} verified entries, {len(files)} added")


if __name__ == "__main__":
    main()

