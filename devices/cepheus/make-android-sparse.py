#!/usr/bin/env python3
"""Wrap a raw image in Android sparse RAW chunks and verify the expanded SHA-256."""
import argparse
import hashlib
import json
from pathlib import Path
import struct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    source, destination = args.source.resolve(), args.destination.resolve()
    if source == destination or destination.exists():
        raise SystemExit('Use a new destination distinct from the source.')
    block, chunk = 4096, 16 * 1024 * 1024
    size = source.stat().st_size
    if not size or size % block or size // block > 0xffffffff:
        raise SystemExit('Source must contain a positive whole number of 4096-byte blocks.')
    count = (size + chunk - 1) // chunk
    temporary = destination.with_name(destination.name + '.partial')
    original = hashlib.sha256()
    with source.open('rb') as src, temporary.open('xb') as out:
        out.write(struct.pack('<IHHHHIIII', 0xed26ff3a, 1, 0, 28, 12, block, size // block, count, 0))
        for _ in range(count):
            data = src.read(chunk)
            if not data or len(data) % block:
                raise ValueError('Source changed during conversion.')
            original.update(data)
            out.write(struct.pack('<HHII', 0xcac1, 0, len(data) // block, len(data) + 12))
            out.write(data)
        if src.read(1):
            raise ValueError('Source grew during conversion.')
    expanded, done = hashlib.sha256(), 0
    with temporary.open('rb') as src:
        header = struct.unpack('<IHHHHIIII', src.read(28))
        if header != (0xed26ff3a, 1, 0, 28, 12, block, size // block, count, 0):
            raise ValueError('Invalid sparse header.')
        for _ in range(count):
            kind, reserved, blocks, total = struct.unpack('<HHII', src.read(12))
            if kind != 0xcac1 or reserved or total != 12 + blocks * block:
                raise ValueError('Invalid sparse RAW chunk.')
            remaining = blocks * block
            while remaining:
                data = src.read(min(1024 * 1024, remaining))
                if not data:
                    raise ValueError('Truncated sparse data.')
                expanded.update(data)
                done += len(data)
                remaining -= len(data)
        if src.read(1) or done != size or expanded.digest() != original.digest():
            raise ValueError('Expanded image does not match source.')
    temporary.replace(destination)
    report = dict(source=str(source), destination=str(destination), expanded_bytes=size,
                  expanded_sha256=expanded.hexdigest(), chunks=count, format='Android sparse v1 RAW only')
    destination.with_name(destination.name + '.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report), flush=True)


if __name__ == '__main__':
    main()
