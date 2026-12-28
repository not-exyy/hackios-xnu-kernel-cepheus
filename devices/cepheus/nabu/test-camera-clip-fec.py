#!/usr/bin/env python3
"""Offline TRIO exporter/receiver checks. Set CAMERA_FEC_LARGE=1 to test full-size transfers."""
import base64
from hashlib import sha256
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import time
import unittest
import zlib

HERE = Path(__file__).resolve().parent
CLIP = runpy.run_path(str(HERE / 'camera-clip.py'))
Movie, ROW = CLIP['Movie'], CLIP['ROW']
COLUMNS = 2048

# Exercise the exact device send_clip(), including framing and checksums, on
# synthetic bytes from stdin. Never call the phone entry point or sleep.
HARNESS = r"""
#include <unistd.h>
#define main unused_export_main
#define usleep(n) ((void)0)
#define CEPHEUS_TRIO 66
#include "camera-clip-export.c"
#undef main
int main(void) {
    struct stat s;
    if (fstat(STDIN_FILENO, &s) || s.st_size <= 0 || s.st_size > MAX_BYTES) return 1;
    size_t size = (size_t)s.st_size;
    uint8_t *data = malloc(size);
    if (!data || fread(data, 1, size, stdin) != size) return 1;
    console = STDOUT_FILENO;
    return !send_clip(data, size);
}
"""


def record(kind, digest, seq, row):
    return b'VCLIP2 %s %s %d %08x %s\n' % (
        kind, digest, seq, zlib.crc32(row), base64.b64encode(row))


class Parser(unittest.TestCase):
    def test_bad_rows_do_not_advance(self):
        row = os.urandom(ROW)
        digest = sha256(row).hexdigest().encode()
        begin = b'VCLIP2 B %s 672 1 1\n' % digest
        data = record(b'D', digest, 0, row)
        movie = Movie()
        movie.read(begin.replace(b'1 1\n', b'1 50\n'))
        self.assertIsNone(movie.digest)
        movie.read(begin + data[:-12] + b'\n' + data.replace(b'VCLIP2', b'VCLIP1'))
        movie.read(record(b'P', digest, 48 * COLUMNS, row) + record(b'D', digest, 1, row))
        movie.read(data[:-4] + b'!!!\n')
        movie.read(data.replace(b'%08x' % zlib.crc32(row), b'%08x' % (zlib.crc32(row) ^ 1)))
        self.assertEqual(len(movie.rows) + movie.parity_count, 0)
        self.assertIsNone(movie.contents())
        movie.read(data)
        self.assertEqual(movie.contents(), row)  # No E marker.
        self.assertEqual(movie.finished_pass, 0)
        movie = Movie()
        movie.read(begin + record(b'D', digest, 0, row[::-1]))
        with self.assertRaisesRegex(ValueError, 'digest'):
            movie.contents()

    def test_duplicate_parity_does_not_count_twice(self):
        movie = Movie()
        digest = b'1' * 64
        size = (COLUMNS + 1) * ROW
        movie.read(b'VCLIP2 B %s %d %d 1\n' % (digest, size, COLUMNS + 1))
        movie.read(record(b'P', digest, 2 * COLUMNS, bytes(ROW)) * 3)
        self.assertEqual((movie.parity_count, movie.parity_planes, movie.finished_pass), (1, 1, 3))
        self.assertEqual(movie.fec.needed[0], 1)
        self.assertIsNone(movie.contents())

    def test_too_many_erasures(self):
        movie = Movie()
        digest = b'0' * 64
        count = 49 * COLUMNS
        movie.read(b'VCLIP2 E %s %d %d 49\n' % (digest, ROW * count, count))
        for plane in range(48):
            movie.read(record(b'P', digest, plane * COLUMNS, bytes(ROW)))
        self.assertEqual(movie.finished_pass, movie.last_pass)
        self.assertEqual(movie.fec.needed[0], 1)
        self.assertIsNone(movie.contents())


@unittest.skipUnless(sys.platform == 'darwin', 'device exporter uses Apple SDK APIs')
class Export(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.binary = Path(temp.name) / "clip-test"
        subprocess.run(["cc", "-O2", "-I", HERE, "-x", "c", "-", "-lz", "-o", cls.binary],
                       check=True, input=HARNESS.encode())

    def transfer(self, size, bursts):
        count = (size + ROW - 1) // ROW
        with tempfile.TemporaryFile() as source:
            expected = sha256()
            for pos in range(0, size, 1 << 20):
                block = os.urandom(min(1 << 20, size - pos))
                expected.update(block)
                source.write(block)
            source.seek(0)
            movie = Movie()
            seen = tail = lost = 0
            lines = []
            with subprocess.Popen([self.binary], stdin=source, stdout=subprocess.PIPE) as sender:
                for line in sender.stdout:
                    if line.startswith(b'VCLIP2 E '):
                        tail += int(line.endswith(b' 49\n'))
                        continue  # Lose all E markers including the repeated tail.
                    if line.startswith((b'VCLIP2 D ', b'VCLIP2 P ')):
                        drop = any(a <= seen < b for a, b in bursts)
                        if drop and seen < count:
                            lost += 1
                        seen += 1
                        if drop:
                            continue
                    if movie.fec and not movie.fec.pending:
                        continue  # Stop receiving at the first sufficient snapshot.
                    lines.append(line)
                    if len(lines) == 1024:
                        movie.read(b''.join(lines))
                        lines = lines[-64:]  # Overlapping snapshots.
                        if movie.fec.pending:
                            self.assertIsNone(movie.contents())
                self.assertEqual(sender.wait(), 0)
            movie.read(b''.join(lines))
            self.assertEqual((seen, tail), (count + 48 * COLUMNS, 4))
            self.assertEqual((movie.version, movie.last_pass), (2, 49))
            self.assertEqual(len(movie.rows), count - lost)
            if lost < 48 * COLUMNS:
                self.assertLess(movie.parity_planes, 48)
            started = time.monotonic()
            data = movie.contents()
            elapsed = time.monotonic() - started
            self.assertIsNotNone(data)
            self.assertEqual(sha256(data).digest(), expected.digest())
            self.assertEqual(movie.repaired, lost)
            print(f"{count} rows, {lost} restored in {elapsed:.3f}s "
                  f"from {movie.parity_planes} parity planes", flush=True)

    def test_bursts(self):
        count = 4 * COLUMNS + 17
        self.transfer(count * ROW - 23, [(0, 1000), (2050, 3500), (count - 900, count + 1148),
                                         (count + 2000, count + 3999), (count + 7100, count + 8500)])

    @unittest.skipUnless(os.environ.get("CAMERA_FEC_LARGE"), "large bundle")
    def test_trio(self):
        count = 147908
        self.transfer(count * ROW - 3, [(n * 18000, n * 18000 + 1600) for n in range(8)] +
                      [(count + 500, count + 2100), (count + 4500, count + 6100)])

    @unittest.skipUnless(os.environ.get("CAMERA_FEC_LARGE"), "maximum bundle")
    def test_maximum(self):
        for mib in (160, 240):
            self.transfer(mib * 1024 * 1024, [(0, 48 * COLUMNS)])


if __name__ == '__main__':
    unittest.main()
