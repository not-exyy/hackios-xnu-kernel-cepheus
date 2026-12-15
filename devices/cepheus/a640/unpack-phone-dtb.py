"""Recover selected FDT blobs from a capture-live log and check the device hashes."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import zlib

def extract(log, out):
    records, streams, done = {}, {}, set()
    # A timer log can interrupt a console write. Remove only complete, named
    # timer messages. Chunk offsets and the device SHA still verify every byte.
    log = re.sub(r'tl: [^\n]*\n', '', log)
    for line in log.splitlines():
        found = re.fullmatch(r'DTBFILE (boot|dtbo) (\d+) (\d+) (\d+) ([0-9a-f]{64})',line)
        if found:
            part, idx, off, size, digest = found.groups()
            key = f'{part}-{int(idx):02d}'
            if key in records:
                raise ValueError(f'Duplicate {key}')
            records[key] = dict(partition=part,index=int(idx),offset=int(off),bytes=int(size),sha256=digest)
        found = re.fullmatch(r'DTBDATA (boot|dtbo) (\d+) (\d+) ([0-9a-f]+)',line)
        if found:
            part, idx, pos, data = found.groups()
            key = f'{part}-{int(idx):02d}'
            buf = streams.setdefault(key,bytearray())
            if key not in records or len(buf) != int(pos):
                raise ValueError(f'Missing or out-of-order {key} data at {pos}')
            buf.extend(bytes.fromhex(data))
        if line in ('DTBRESULT boot ok','DTBRESULT dtbo ok'):
            done.add(line.split()[1])
    if done != {'boot','dtbo'} or not streams:
        raise ValueError('Incomplete capture')
    recovered = {}
    for key, buf in streams.items():
        obj = zlib.decompressobj()
        data = obj.decompress(buf, records[key]['bytes']+1)
        if (not obj.eof or obj.unused_data or len(data) != records[key]['bytes'] or
                hashlib.sha256(data).hexdigest() != records[key]['sha256']):
            raise ValueError(f'Corrupt export for {key}')
        recovered[key] = data
    out.mkdir(parents=True)
    for key,data in recovered.items():
        (out/(key+'.dtb')).write_bytes(data)
    (out/'manifest.json').write_text(json.dumps(records,indent=2)+'\n')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log',type=Path)
    parser.add_argument('output',type=Path)
    args = parser.parse_args()
    extract(args.log.read_text(), args.output)
