"""Validate a private Mi 9 storage profile, or audit var_store via idle RX2."""
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import struct
import uuid
import zlib


BLOCK = 4096
SLOT_BYTES = 2 << 30
FIRST = 8 << 30
END = FIRST + 2 * SLOT_BYTES
HEADER = struct.Struct('<8sIIQQQQII')
APFS = uuid.UUID('7c3457ef-0000-11aa-aa11-00306543ecac')
ENTRY = struct.Struct('<16s16sQQQ72s')
GPT_HEADER = struct.Struct('<8sIIIIQQQQ16sQIII')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def validate_gpt(data):
    """Match the XGPT0001 layout used by both archive and resident readers."""
    require(len(data) == 5 * BLOCK, 'Expected a five-block GPT snapshot')
    magic, lun, bs, last, size, span = struct.unpack_from('<8sIIQII', data)
    require((magic, lun, bs, size, span) == (b'XGPT0001', 0, BLOCK, BLOCK, BLOCK)
            and not any(data[32:BLOCK]) and last < 0xffffffff, 'Unsupported LUN or descriptor')
    table = data[2 * BLOCK:3 * BLOCK]
    require(table == data[4 * BLOCK:], 'GPT tables differ')
    disk = data[BLOCK + 56:BLOCK + 72]
    require(any(disk), 'Missing disk GUID')
    for offset, at, other, start in ((BLOCK, 1, last, 2), (3 * BLOCK, last, 1, last - 4)):
        header = data[offset:offset + GPT_HEADER.size]
        fields = GPT_HEADER.unpack(header)
        crc = zlib.crc32(header[:16] + bytes(4) + header[20:])
        require(fields == (b'EFI PART', 0x10000, GPT_HEADER.size, crc, 0, at, other, 6, last - 5,
                           disk, start, 32, ENTRY.size, zlib.crc32(table)), 'Invalid GPT header or CRC')
    seen = {disk}
    ranges = []
    name = 'darwin'.encode('utf-16le')
    for i, (kind, uid, lo, hi, flags, label) in enumerate(ENTRY.iter_unpack(table), 1):
        if not any(kind):
            require(i != 32, 'Missing darwin partition')
            continue
        require(any(uid) and uid not in seen and 6 <= lo <= hi <= last - 5, 'Invalid partition')
        require(all(hi < a or lo > b for a, b in ranges), 'Overlapping partitions')
        seen.add(uid)
        ranges.append((lo, hi))
        if i != 32:
            require(not label.startswith(name + bytes(2)), 'Ambiguous darwin partition')
    require(kind == APFS.bytes_le and not flags and label == name.ljust(72, b'\0')
            and hi == last - 5 and hi - lo >= END // BLOCK,
            'Expected APFS darwin at entry 32 with room for both slots and the trailing guard')
    return lo, hi, last, table[-ENTRY.size:]


def load_profile(path):
    raw = json.loads(path.read_text())
    require(isinstance(raw, dict) and {'gpt', 'gpt_sha256'} <= raw.keys() <= {
        'gpt', 'gpt_sha256', 'loader_sha256', 'provider_sha256', 'platforms', 'platforms_sha256'
    }, 'Expected GPT path and pins in CEPHEUS_UFS_PROFILE')
    loaders = raw.get('loader_sha256', [])
    require(isinstance(loaders, list), 'loader_sha256 must be a list')
    require(('platforms' in raw) == ('platforms_sha256' in raw), 'Supply both platforms and its pin')
    for digest in loaders + [v for k, v in raw.items() if k.endswith('_sha256') and k != 'loader_sha256']:
        require(isinstance(digest, str) and re.fullmatch('[a-f0-9]{64}', digest), 'Invalid SHA-256 pin')
    snapshot = path.parent / raw['gpt']
    require(snapshot.is_file() and snapshot.stat().st_size == 5 * BLOCK, 'Expected a local XGPT0001 file')
    data = snapshot.read_bytes()
    require(sha256(data).hexdigest() == raw['gpt_sha256'], 'GPT pin mismatch')
    return raw, snapshot, validate_gpt(data)


GPT_PATH = GPT_SHA256 = PROVIDER_SHA256 = PLATFORMS_PATH = PLATFORMS_SHA256 = None
DARWIN_FIRST = DARWIN_LAST = DARWIN_BLOCKS = DISK_LAST = GPT_RECORD = None
LOADER_SHA256S = frozenset()
if os.environ.get('CEPHEUS_UFS_PROFILE'):
    profile = Path(os.environ['CEPHEUS_UFS_PROFILE']).resolve()
    settings, GPT_PATH, geometry = load_profile(profile)
    DARWIN_FIRST, DARWIN_LAST, DISK_LAST, GPT_RECORD = geometry
    DARWIN_BLOCKS = DARWIN_LAST - DARWIN_FIRST + 1
    GPT_SHA256 = settings['gpt_sha256']
    LOADER_SHA256S = frozenset(settings.get('loader_sha256', []))
    PROVIDER_SHA256 = settings.get('provider_sha256')
    if 'platforms' in settings:
        PLATFORMS_PATH = profile.parent / settings['platforms']
        PLATFORMS_SHA256 = settings['platforms_sha256']


def profile_header():
    require(GPT_SHA256, 'Set CEPHEUS_UFS_PROFILE to a private, pinned profile')
    return (f'#define CEPHEUS_GPT_SHA256 "{GPT_SHA256}"\n'
            f'#define CEPHEUS_DARWIN_FIRST {DARWIN_FIRST}ULL\n'
            f'#define CEPHEUS_DARWIN_LAST {DARWIN_LAST}ULL\n'
            f'#define CEPHEUS_DARWIN_BLOCKS {DARWIN_BLOCKS}ULL\n'
            f'#define CEPHEUS_DISK_LAST {DISK_LAST}ULL\n')


def provider_header():
    prefix = profile_header()
    return prefix + '#define CEPHEUS_GPT_RECORD {' + ','.join(map(str, GPT_RECORD)) + '}\n'


def private_board():
    require(GPT_RECORD, 'No validated GPT')
    board = Path(__file__).with_name('board.dts').read_text()
    marker = '// No UFS write target. Generate a private board with ufs_var.py.'
    require(board.count(marker) == 1 and 'storage {' not in board, 'Expected the public board template')
    return board.replace(marker, f'''storage {{
		type-guid = "{APFS}";
		unique-guid = "{uuid.UUID(bytes_le=GPT_RECORD[16:32])}";
		first-lba = <{DARWIN_FIRST}>;
		last-lba = <{DARWIN_LAST}>;
		write-first = <{FIRST // BLOCK}>;
		write-end = <{END // BLOCK}>;
	}};''')


def audit_slots(read_at):
    slots = []
    for slot in range(2):
        start = FIRST + slot * SLOT_BYTES
        data = read_at(start, BLOCK)
        if len(data) != BLOCK:
            raise ValueError(f'Incomplete var_store slot {slot} header')
        if not any(data):
            slots.append({'slot': slot, 'state': 'empty'})
            continue
        magic, version, index, generation, size, entries, epoch, crc, head_crc = HEADER.unpack_from(data)
        if (magic != b'RDWVAR\0\0' or version != 1 or index != slot or generation == 0 or entries == 0 or
                not 0 < size <= SLOT_BYTES - BLOCK or
                zlib.crc32(data[:HEADER.size - 4] + bytes(4)) != head_crc):
            raise ValueError(f'Unrecognized var_store slot {slot} header')
        checksum = 0
        for offset in range(0, size, 2 << 20):
            wanted = min(2 << 20, size - offset)
            padded = (wanted + BLOCK - 1) & -BLOCK
            data = read_at(start + BLOCK + offset, padded)
            if len(data) != padded:
                raise ValueError(f'Incomplete var_store slot {slot} archive')
            checksum = zlib.crc32(data[:wanted], checksum)
        if checksum != crc:
            raise ValueError(f'Corrupt var_store slot {slot} archive')
        slots.append({'slot': slot, 'state': 'verified', 'generation': generation,
                      'bytes': size, 'entries': entries, 'epoch': epoch, 'crc32': f'{crc:08x}'})
    return slots


if __name__ == '__main__':
    from argparse import ArgumentParser

    parser = ArgumentParser(description='Generate private board files from CEPHEUS_UFS_PROFILE')
    parser.add_argument('output', type=Path, help='new private directory')
    output = parser.parse_args().output
    if not GPT_SHA256:
        parser.error('Set CEPHEUS_UFS_PROFILE first')
    board, header = private_board(), profile_header()
    output.mkdir(mode=0o700)
    (output / 'board.dts').write_text(board)
    (output / 'cepheus-ufs-profile.h').write_text(header)
