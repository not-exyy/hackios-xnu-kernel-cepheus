"""Read and validate the HakiOS var_store slots via the idle RX2 service."""

import struct
import zlib


BLOCK = 4096
SLOT_BYTES = 2 << 30
FIRST = 8 << 30
END = FIRST + 2 * SLOT_BYTES
HEADER = struct.Struct('<8sIIQQQQII')
GPT_SHA256 = '640d67e51cbedd97eecc09736d74f7d953f05c8b15a8b62cb97b19d0af32d0a1'
LOADER_SHA256S = frozenset((
    '90083ffe703c0020f4069fbaa76a257279bea23934e7db16895d7abc95696895',
    '1eb483bc24b2b48ebee6be7f99805910f9cbb0aa45f987017f92f6b33d654107',
    '222c65c3c82913c99f54848579a28536ce4dbd2810a911a5d5b7ebc99d4b0e1f',
    '23b33d21ce0a4e3212aca2e7c555a04abebbec083200881a026c8f7943030cc8',
))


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
