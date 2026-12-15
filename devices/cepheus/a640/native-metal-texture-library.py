#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Embed the checked-in MIT shader fixtures for the FD640 texture probe."""
from hashlib import sha256
from pathlib import Path
import os
import re
import shutil
import struct
import subprocess
import sys


def tag(name, value):
    return name + struct.pack('<H', len(value)) + value


def coverage_bitcode():
    assembler = os.environ.get('LLVM_AS') or shutil.which('llvm-as') or '/opt/homebrew/opt/llvm/bin/llvm-as'
    source = Path(__file__).with_name('native-metal-coverage.ll')
    return subprocess.check_output([assembler, str(source), '-o', '-'])


def make_library():
    fixtures = Path(__file__).resolve().parents[3] / 'components/metal/plugin/tests/fixtures'
    functions = [('tri_color_vs', 0), ('tri_flat_vs', 0), ('tri_tex_fs', 1),
                 ('tri_mrt_fs', 1), ('tri_fb_fs', 1), ('tri_attr_vs', 0),
                 ('dual_fs', 1), ('coverage_fs', 1)]
    entries = bytearray()
    bitcode = bytearray()
    # MTLB's two per-function metadata sections each contain an empty sized entry.
    empty = struct.pack('<I', 8) + b'ENDT'
    metadata = empty * len(functions)
    for index, (name, kind) in enumerate(functions):
        if name == 'coverage_fs':
            module = coverage_bitcode()
        else:
            header = (fixtures / (name + '_bc.hpp')).read_text()
            array = header.split(name + '_bc[] = {', 1)[1].split('};', 1)[0]
            module = bytes(int(v, 16) for v in re.findall(r'0x([0-9a-fA-F]{2})\b', array))
        magic, version, start, length = struct.unpack_from('<4I', module)
        if magic != 0x0b17c0de or version or start + length > len(module) or module[start:start+4] != b'BC\xc0\xde':
            raise ValueError('Invalid LLVM bitcode wrapper for ' + name)
        body = (tag(b'NAME', name.encode() + b'\0') + tag(b'TYPE', bytes([kind])) +
                tag(b'HASH', sha256(module).digest()) +
                tag(b'OFFT', struct.pack('<3Q', index * len(empty), index * len(empty), len(bitcode))) +
                tag(b'VERS', struct.pack('<4H', 2, 5, 3, 0)) +
                tag(b'MDSZ', struct.pack('<Q', len(module))) + b'ENDT')
        entries.extend(struct.pack('<I', 4 + len(body)) + body)
        bitcode.extend(module)
    listing = struct.pack('<I', len(functions)) + entries
    extensions = tag(b'UUID', sha256(bitcode).digest()[:16]) + b'ENDT'
    public = 0x58 + len(listing) + len(extensions)
    private = public + len(metadata)
    data = private + len(metadata)
    # MTLB 1.2, iOS device AIR library, minimum iOS 16.5.
    header = b'MTLB' + struct.pack('<HHHBBHH', 1, 2, 5, 0, 0x82, 16, 5)
    return (header + struct.pack('<9Q', data + len(bitcode), 0x58, len(entries),
                                 public, len(metadata), private, len(metadata), data, len(bitcode)) +
            listing + extensions + metadata + metadata + bitcode)


if __name__ == '__main__':
    Path(sys.argv[1]).write_bytes(make_library())
