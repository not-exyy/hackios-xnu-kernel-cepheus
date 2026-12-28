#!/usr/bin/env python3
"""Exercise private storage admission using synthetic GPTs only."""
from contextlib import contextmanager
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import uuid
import zlib


HERE = Path(__file__).resolve().parent
MODULE = str(HERE / 'ufs_var.py')
ENV = 'CEPHEUS_UFS_PROFILE'
FIRST = 1 << 20
LAST = (1 << 23) - 1
APFS = uuid.UUID('7c3457ef-0000-11aa-aa11-00306543ecac').bytes_le


def snapshot(first=FIRST, last=LAST, kind=APFS, name='darwin', flags=0, previous=None):
    desc = struct.pack('<8sIIQII', b'XGPT0001', 0, 4096, last, 4096, 4096)
    table = bytearray(4096)
    entry = struct.Struct('<16s16sQQQ72s')
    entry.pack_into(table, 31 * 128, kind, uuid.UUID(int=2).bytes_le, first, last - 5, flags,
                    name.encode('utf-16le'))
    if previous:
        hi, other_name, uid = previous
        entry.pack_into(table, 0, kind, uuid.UUID(int=uid).bytes_le, 6, hi, 0, other_name.encode('utf-16le'))

    def header(at, other, start):
        h = bytearray(4096)
        struct.pack_into('<8sIIIIQQQQ16sQIII', h, 0, b'EFI PART', 0x10000, 92, 0, 0, at, other,
                         6, last - 5, uuid.UUID(int=1).bytes_le, start, 32, 128, zlib.crc32(table))
        struct.pack_into('<I', h, 16, zlib.crc32(h[:92]))
        return h

    return desc.ljust(4096, b'\0') + header(1, last, 2) + table + header(last, 1, last - 4) + table


@contextmanager
def synthetic_profile():
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        path = root / 'profile.json'
        data = snapshot()
        board = b'#error host fixture only\n'
        (root / 'snapshot.bin').write_bytes(data)
        (root / 'platforms.h').write_bytes(board)
        path.write_text(json.dumps(dict(gpt='snapshot.bin', gpt_sha256=sha256(data).hexdigest(),
                                        platforms='platforms.h', platforms_sha256=sha256(board).hexdigest())))
        with patch.dict(os.environ, {ENV: str(path)}):
            yield path


class StorageTests(unittest.TestCase):
    def setUp(self):
        with patch.dict(os.environ, {ENV: ''}):
            self.ufs = runpy.run_path(MODULE)

    def test_locked(self):
        self.assertIsNone(self.ufs['GPT_SHA256'])
        self.assertFalse(self.ufs['LOADER_SHA256S'])
        self.assertNotIn('storage {', (HERE / 'board.dts').read_text())
        for name in ('private_board', 'profile_header', 'provider_header'):
            self.assertRaises(ValueError, self.ufs[name])

    def test_profiles(self):
        check = self.ufs['validate_gpt']
        for start in (FIRST, FIRST * 2):
            self.assertEqual(check(snapshot(first=start))[:3], (start, LAST - 5, LAST))
        with synthetic_profile() as path:
            module = runpy.run_path(MODULE)
            self.assertEqual(module['GPT_RECORD'], snapshot()[3 * 4096 - 128:3 * 4096])
            self.assertIn(f'first-lba = <{FIRST}>;', module['private_board']())
            self.assertIn('write-end = <3145728>;', module['private_board']())
            self.assertIn('"ufs_write=0"', module['private_board']())
            self.assertIn(f'CEPHEUS_DISK_LAST {LAST}ULL', module['provider_header']())
            self.assertFalse(module['LOADER_SHA256S'])
            for bad in ({'gpt_sha256': '0' * 64}, {'provider_sha256': 'abc'},
                        {'loader_sha256': '*'}, {'loader_sha256': ['']}, {'write_end': LAST}):
                saved = path.read_text()
                path.write_text(json.dumps(dict(json.loads(saved), **bad)))
                self.assertRaises(ValueError, runpy.run_path, MODULE)
                path.write_text(saved)
            out = path.parent / 'private'
            subprocess.run([sys.executable, MODULE, out], check=True)
            self.assertEqual((out / 'board.dts').read_text(), module['private_board']())
            self.assertEqual((out / 'cepheus-ufs-profile.h').read_text(), module['profile_header']())
            refused = subprocess.run([sys.executable, HERE / 'a640/build-ufs-var-provider.py',
                                      '--archive', '--verify', out], capture_output=True)
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn(b'provider_sha256', refused.stderr)

    def test_invalid_gpt(self):
        check = self.ufs['validate_gpt']
        for offset in (0, 8, 12, 16, 24, 28, 4096, 4112, 8192, 12288, 12344, 20479):
            bad = bytearray(snapshot())
            bad[offset] ^= 1
            self.assertRaises(ValueError, check, bad)
        for data in (snapshot()[:-1], snapshot(name='other'), snapshot(kind=bytes(16)), snapshot(flags=1),
                     snapshot(first=LAST - 3145728), snapshot(last=1 << 32), snapshot(first=1),
                     snapshot(previous=(FIRST, 'overlap', 3)), snapshot(previous=(700, 'darwin', 3)),
                     snapshot(previous=(700, 'duplicate', 2))):
            self.assertRaises(ValueError, check, data)

    def test_slot_audit(self):
        audit = self.ufs['audit_slots']
        self.assertEqual([s['state'] for s in audit(lambda at, n: bytes(n))], ['empty', 'empty'])
        self.assertRaises(ValueError, audit, lambda at, n: bytes(n - 1))
        self.assertRaises(ValueError, audit, lambda at, n: b'!' * n)


if __name__ == '__main__':
    unittest.main()
