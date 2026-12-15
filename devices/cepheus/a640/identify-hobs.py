#!/usr/bin/env python3
"""Match RX2 handoff GUIDs to named declarations in a local EDK2 DEC tree."""

import argparse
from collections import defaultdict
from pathlib import Path
import re
import sys


MU = Path(__file__).resolve().parents[3] / "references/mu-silicium-source"
GUID = r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"
RECORD = re.compile(r"^\s*(?:\(bootloader\)\s*)?handoff:\s+(hob|table)\s+(\S+)")
HEX = r"0x[0-9a-f]+"
TRIPLE = r"\s*,\s*".join([HEX] * 3)
OCTETS = r"\s*,\s*".join([HEX] * 8)
INITIALIZER = rf"\{{\s*{TRIPLE}\s*,\s*\{{\s*{OCTETS}\s*\}}\s*\}}"
DECL = re.compile(rf"^[ \t]*(\w+)\s*=\s*({GUID}|{INITIALIZER})[ \t]*$", re.M | re.I)


def canonical(value):
    if not value.startswith("{"):
        return value.lower()
    numbers = [int(word, 16) for word in re.findall(HEX, value, re.I)]
    widths = (8, 4, 4, 2, 2, 2, 2, 2, 2, 2, 2)
    fields = [f"{n:0{w}x}" for n, w in zip(numbers, widths)]
    if any(len(field) != w for field, w in zip(fields, widths)):
        return None
    return "-".join([*fields[:3], "".join(fields[3:5]), "".join(fields[5:])])


def symbols(path):
    # Keep original line offsets when filtering out PCDs, comments and metadata.
    selected = False
    lines = []
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        code = line.partition("#")[0].strip()
        if code.startswith("["):
            names = [s.strip().split(".")[0].lower() for s in code.strip("[]").split(",")]
            selected = any(s in {"guids", "protocols", "ppis"} for s in names)
            code = ""
        lines.append(code if selected else "")
    source = "\n".join(lines)
    for match in DECL.finditer(source):
        guid = canonical(match[2])
        if guid is not None:
            yield guid, match[1], source.count("\n", 0, match.start(1)) + 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", nargs="?", type=argparse.FileType("r", encoding="utf-8"),
                        default=sys.stdin, help="RX2 log, or - for stdin (default)")
    parser.add_argument("--dec-root", type=Path, default=MU,
                        help="local Mu/EDK2 source checkout (default: references/mu-silicium-source)")
    args = parser.parse_args()
    index = defaultdict(list)
    files = sorted(args.dec_root.rglob("*.dec"))
    if not files:
        parser.error(f"no DEC files under {args.dec_root}")
    for path in files:
        for guid, name, line in symbols(path):
            index[guid].append(f"{name}  {path.relative_to(args.dec_root)}:{line}")
    print(f"DEC root {args.dec_root} ({len(files)} files)", file=sys.stderr)
    found = False
    for number, line in enumerate(args.log, 1):
        match = RECORD.match(line.replace("\0", ""))
        if not match:
            continue
        kind, guid = match.groups()
        if not re.fullmatch(GUID, guid):
            parser.error(f"line {number}: invalid canonical GUID {guid!r}")
        found = True
        for description in index.get(guid, ("unknown",)):
            print(f"handoff: {kind} {guid}  {description}")
    if not found:
        parser.error("no handoff GUID records in input")


if __name__ == "__main__":
    main()
