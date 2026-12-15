#!/usr/bin/env python3
"""Decode named regions in the cepheus stock XBL DALSys image, entirely offline."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

XBL = 'dbc43462bde9b908660143664f03a528bc3bd0b7f9a5e9de1046645b53cd00d8'
DALSYS = '25775d77d6152595f359d2b27da5db747bc7d3887d3068cb91f5d19f21385e83'


def extract(xbl):
    from uefi_firmware.uefi import FirmwareFile, FirmwareVolume
    import re

    def images(node):
        if isinstance(node, FirmwareFile) and any(
                entry.type == 0x15 and entry.name == 'DALSys' for entry in node.sections):
            yield from (entry.data for entry in node.sections if entry.type == 0x10)
        for child in getattr(node, 'objects', ()):
            yield from images(child)

    matches = []
    for marker in re.finditer(b'_FVH', xbl):
        volume = FirmwareVolume(xbl[marker.start() - 40:])
        if volume.valid_header and volume.process():
            matches.extend(images(volume))
    if len(matches) != 1:
        raise ValueError('Expected exactly one DALSys PE image in the pinned stock XBL')
    return matches[0]


def decode(data):
    if hashlib.sha256(data).hexdigest() != DALSYS:
        raise ValueError('Unrecognized DALSys image')
    # In this pinned PE, data and string RVAs have identical file offsets.
    def cstring(rva):
        return data[rva:data.index(b'\0', rva)].decode('ascii')

    record = 0x2c9c0
    name, base, span, alias, first = struct.unpack_from('<5Q', data, record)
    if (cstring(name), base, span, alias) != ('AOSS', 0xb000000, 0x4000000, base):
        raise ValueError('Unexpected AOSS parent descriptor')
    regions = {}
    for pos in range(first, len(data) - 23, 24):
        name, offset, size = struct.unpack_from('<3Q', data, pos)
        if not name:
            break
        name = cstring(name)
        if name.startswith('RPMH_ARC_ARC_'):
            if not size or offset + size > span or name in regions:
                raise ValueError('Invalid or duplicate ARC region')
            regions[name] = dict(physical_base=hex(base + offset), size=hex(size))
    if len(regions) != 10:
        raise ValueError('Unexpected ARC descriptor count')
    return dict(xbl_sha256=XBL, dalsys_sha256=DALSYS, regions=regions)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xbl', type=Path)
    path = parser.parse_args().xbl
    xbl = path.read_bytes()
    if hashlib.sha256(xbl).hexdigest() != XBL:
        parser.exit(1, 'XBL SHA-256 differs from the verified cepheus OTA\n')
    print(json.dumps(decode(extract(xbl)), indent=2))


if __name__ == '__main__':
    main()
