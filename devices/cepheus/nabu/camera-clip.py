#!/usr/bin/env python3
"""Reassemble a new Camera movie from the read-only RAM test's console records."""
import base64
import binascii
from hashlib import sha256
from pathlib import Path
import re
import runpy
import struct
import zlib

ROW = 672
GROUP = 16
MAX_SIZE = 160 * 1024 * 1024
DESCRIPTOR = re.compile(rb"VCLIP([12]) ([BE]) ([0-9a-f]{64}) (\d{1,9}) (\d{1,6}) ([1-9]\d?)(?=\W|$)")
DATA = re.compile(rb"VCLIP([12]) ([DP]) ([0-9a-f]{64}) (\d{1,6}) ([0-9a-f]{8}) ([+\/A-Za-z0-9=]{1,896})")
INTERLEAVED = re.compile(
    rb"(?:tl: |adreno-native: |camera: |battery: |MiniIOSurface: |MiniIOMobileFramebuffer: |"
    rb"CEPHEUS_CPU |hakios: |a640: |darwin: |\.{3} swaps waited for the fr)[^\x00\r\n]{1,600}\r?\n"
)


class Movie:
    def __init__(self):
        self.digest = None
        self.size = 0
        self.count = 0
        self.finished_pass = 0
        self.version = 1
        self.last_pass = 3
        self.fec = None
        self.parity_planes = 0
        self._planes = set()
        self.rows = {}
        self.parity = {}
        self.repaired = 0

    @property
    def parity_count(self):
        return len(self.parity)

    def read(self, log):
        # A snapshot overlaps previous ones and may end in the middle of a row.
        self._read(log)
        # A concurrent kernel message can split a console write. A repaired
        # row still needs its own CRC and the completed movie's digest.
        # VCLIP2 handles torn records as erasures without a second scan.
        if self.version == 1:
            self._read(INTERLEAVED.sub(b"", log))

    def _read(self, log):
        for version, marker, digest, size, count, number in DESCRIPTOR.findall(log):
            version, size, count, number = map(int, (version, size, count, number))
            last_pass = 3 if version == 1 else 49
            if not (number <= last_pass and 0 < size <= (MAX_SIZE if version == 1 else 240 * 1024 * 1024) and count == (size + ROW - 1) // ROW):
                continue
            if self.digest is None:
                self.digest, self.size, self.count = digest, size, count
                self.version, self.last_pass = version, last_pass
                self.parity_limit = (count + GROUP - 1) // GROUP
                if version == 2:
                    fec = runpy.run_path(str(Path(__file__).with_name("camera-clip-fec.py")))
                    self.fec = fec["Decoder"](size, count)
                    self.columns = fec["COLUMNS"]
                    self.parity_limit = self.columns * fec["PLANES"]
            if (self.version, self.digest, self.size, self.count) == (version, digest, size, count):
                if marker == b"E" or version == 2:
                    self.finished_pass = max(self.finished_pass, number - int(marker == b"B"))
        if self.digest is None:
            return
        for version, kind, digest, seq, checksum, encoded in DATA.findall(log):
            seq = int(seq)
            target = self.parity if kind == b"P" else self.rows
            limit = self.parity_limit if kind == b"P" else self.count
            if int(version) != self.version or digest != self.digest or seq >= limit or seq in target:
                continue
            try:
                row = base64.b64decode(encoded, validate=True)
            except binascii.Error:
                continue
            expected_bytes = ROW if kind == b"P" else min(ROW, self.size - seq * ROW)
            if len(row) == expected_bytes and zlib.crc32(row) == int(checksum, 16):
                target[seq] = row
                if self.fec:
                    self.fec.accept(seq)
                    if kind == b"P":
                        plane = seq // self.columns
                        self._planes.add(plane)
                        self.parity_planes = len(self._planes)
                        self.finished_pass = max(self.finished_pass, plane + 1)

    def _repair(self):
        for group, parity in list(self.parity.items()):
            start = group * GROUP
            indices = range(start, min(start + GROUP, self.count))
            missing = [i for i in indices if i not in self.rows]
            if len(missing) > 1:
                continue
            del self.parity[group]
            if missing:
                seq, = missing
                value = int.from_bytes(parity, "little")
                for i in indices:
                    if i != seq:
                        value ^= int.from_bytes(self.rows[i], "little")
                self.rows[seq] = value.to_bytes(ROW, "little")[:self.size - seq * ROW]
                self.repaired += 1

    def contents(self):
        if self.fec:
            if self.fec.pending:
                return None
            if len(self.rows) != self.count:
                self.repaired += self.fec.repair(self.rows, self.parity)
        else:
            if not self.finished_pass:
                return None
            self._repair()
        if len(self.rows) != self.count:
            return None
        data = b"".join(self.rows[i] for i in range(self.count))
        if len(data) != self.size or sha256(data).hexdigest().encode() != self.digest:
            raise ValueError("RAM recording did not match the device's digest")
        return data


def boxes(data, start, end):
    while start < end:
        if end - start < 8:
            raise ValueError("Truncated QuickTime box")
        size, kind = struct.unpack_from(">I4s", data, start)
        header = 8
        if size == 1:
            header = 16
            if end - start < header:
                raise ValueError("Truncated large QuickTime box")
            size, = struct.unpack_from(">Q", data, start + 8)
        elif size == 0:
            size = end - start
        if not header <= size <= end - start:
            raise ValueError(f"Invalid QuickTime box size for {kind!r}")
        yield kind, start + header, start + size
        start += size


def box(data, start, end, kind):
    matches = [(lo, hi) for tag, lo, hi in boxes(data, start, end) if tag == kind]
    if len(matches) != 1:
        raise ValueError(f"Expected one QuickTime box {kind!r}")
    return matches[0]


def upright_1080p(data):
    """Correct the measured 180° error in this front camera's portrait MOV."""
    moov = box(data, 0, len(data), b"moov")
    video_tracks = []
    for kind, lo, hi in boxes(data, *moov):
        if kind != b"trak":
            continue
        media = box(data, lo, hi, b"mdia")
        hdlr, end = box(data, *media, b"hdlr")
        if end - hdlr >= 12 and data[hdlr + 8:hdlr + 12] == b"vide":
            video_tracks.append(box(data, lo, hi, b"tkhd"))
    if len(video_tracks) != 1:
        raise ValueError("Expected one video track")
    start, end = video_tracks[0]
    offset = {0: 40, 1: 52}.get(data[start] if start < end else -1)
    if offset is None or start + offset + 44 > end:
        raise ValueError("Unsupported QuickTime track header")
    matrix = start + offset
    scale = 1 << 16
    dimensions = struct.unpack_from(">2I", data, matrix + 36)
    original = struct.unpack_from(">9i", data, matrix)
    if dimensions != (1920 * scale, 1080 * scale) or original != (
        0, scale, 0, -scale, 0, 0, 1080 * scale, 0, 1 << 30
    ):
        raise ValueError("Unexpected video geometry or orientation")
    corrected = struct.pack(">9i", 0, -scale, 0, scale, 0, 0, 0, 1920 * scale, 1 << 30)
    return data[:matrix] + corrected + data[matrix + len(corrected):]
