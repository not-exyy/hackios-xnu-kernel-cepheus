#!/usr/bin/env python3
"""Verify firmware paths inside a cepheus RAM-root APFS against the stock OTA manifest."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import stat

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kit', type=Path)
    parser.add_argument('--donor', type=Path, help='Optional Desktop fw-gpu directory')
    args = parser.parse_args()
    stock = json.loads((HERE.parent/'a640-stock.json').read_text())
    kit = json.loads((args.kit/'manifest.json').read_text())
    root = args.kit/'root.apfs'
    raw = root.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    if kit['files']['root.apfs'] != {'bytes':len(raw), 'sha256':digest}:
        parser.exit(1, 'root.apfs differs from the kit manifest\n')
    entries = runpy.run_path(str(HERE.parent/'prepare-clock-root.py'))['read_root'](root)
    print(f'APFS hakios {root}, {len(raw)} bytes, sha256 {digest}')
    for row in stock['firmware']:
        name = Path(row['path']).name
        path = '/fw/a640/' + name
        entry = entries.get(path)
        if (entry is None or not stat.S_ISREG(entry.mode) or len(entry.data) != row['bytes']
                or hashlib.sha256(entry.data).hexdigest() != row['sha256']):
            parser.exit(1, f'{path} differs from {stock["rom"]["build"]} or is missing\n')
        print(f'{path} {row["bytes"]} {row["sha256"]}')
        # The Desktop fw-gpu folder supplies split MDT parts. The complete ELF is OTA-only.
        if args.donor and name != 'a640_zap.elf':
            if (args.donor/name).read_bytes() != entry.data:
                parser.exit(1, f'Donor mismatch: {name}\n')
    print('All seven APFS paths match the stock manifest.')
    if args.donor:
        print('Both GMU/CP files and all four split ZAP files also match the donor.')


if __name__ == '__main__':
    main()
