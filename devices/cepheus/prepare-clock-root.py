#!/usr/bin/env python3
"""Build a small cepheus RAM root with readable lock-screen time on the gpu=0 software renderer."""

import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import stat
import subprocess
import sys
import tempfile
from typing import NamedTuple

APFS_TOOLS = Path(__file__).resolve().parents[2] / "tools/apfs"
sys.path.insert(0, str(APFS_TOOLS))
import apfs

PREFS = "/var/mobile/Library/Preferences/com.apple.springboard.plist"


class Entry(NamedTuple):
    mode: int
    uid: int
    gid: int
    data: bytes | None


def read_root(image, volume_name="hakios"):
    container = apfs.Container(str(image))
    try:
        volume = apfs.pick_volume(container, volume_name)
        root = volume.inode(apfs.ROOT_DIR_INO_NUM)
        entries = {"/": Entry(root.mode, root.owner, root.group, None)}
        for path, name, fid, _ in apfs.walk(volume, apfs.ROOT_DIR_INO_NUM):
            if name in ("", ".", "..") or any(c in name for c in "/\t\n"):
                raise ValueError(f"Unsupported root entry name {name!r}")
            inode = volume.inode(fid)
            if not (inode.is_dir or inode.is_reg or inode.is_link):
                raise ValueError(f"Unsupported file type at {path}")
            entries[path] = Entry(inode.mode, inode.owner, inode.group, None if inode.is_dir else inode.contents())
        return entries
    finally:
        container.close()


def write_root(entries, directory, image, volume_name="hakios"):
    tree = directory / "tree"
    manifest = directory / "ownership"
    with manifest.open("w") as ownership:
        for path, entry in entries.items():
            dest = tree / path.lstrip("/")
            if path != "/":
                print(f"{entry.mode:o}", entry.uid, entry.gid, path[1:], sep="\t", file=ownership)
            if stat.S_ISLNK(entry.mode):
                dest.symlink_to(os.fsdecode(entry.data))
                continue
            if entry.data is None:
                dest.mkdir()
            else:
                dest.write_bytes(entry.data)
            dest.chmod(stat.S_IMODE(entry.mode))
    subprocess.run([sys.executable, APFS_TOOLS / "mkapfs.py", "-z", "-o", image,
                    f"{volume_name}={tree},manifest={manifest}"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="existing cepheus hakios RAM root APFS")
    parser.add_argument("output", type=Path, help="destination for the verified root APFS")
    args = parser.parse_args()
    source, output = args.source.resolve(), args.output.resolve()
    if source == output:
        parser.error("Choose a separate output path to preserve the input image.")
    entries = read_root(source)
    row = f"f\t644\t501\t501\t/private{PREFS}\t{PREFS}".encode()
    if row not in entries["/etc/var.skel"].data.splitlines():
        parser.error("The seed does not install SpringBoard's preferences into the mobile RAM data directory.")

    # CoverSheetKit checks this preference on the time label. The software renderer can
    # draw the poster's selected digits as solid text. Other glass materials keep their settings.
    original = entries[PREFS]
    prefs = plistlib.loads(original.data)
    prefs["SBDisallowGlassTime"] = True
    encoding = plistlib.FMT_BINARY if original.data.startswith(b"bplist00") else plistlib.FMT_XML
    entries[PREFS] = original._replace(data=plistlib.dumps(prefs, fmt=encoding, sort_keys=False))

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as scratch:
        directory = Path(scratch)
        # The image builder uses the basename for its UUIDs. Use the production basename
        # so both outputs are identical even if a copy is given a different filename.
        staged = directory / "root.apfs"
        write_root(entries, directory, staged)
        if read_root(staged) != entries:
            raise ValueError("Packed image differs in contents, permissions or ownership.")
        os.replace(staged, output)
    print(f"{hashlib.sha256(output.read_bytes()).hexdigest()}  {output}")


if __name__ == "__main__":
    main()
