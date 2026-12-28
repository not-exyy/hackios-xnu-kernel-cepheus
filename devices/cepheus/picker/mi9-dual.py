"""Pack the Mi 9 p10 picker, stock Linux and resident OpenDuet into Android boot v1."""

import gzip
import hashlib
import struct
import zlib

PAGE = 4096
SLOT = 2 << 20
PARTITION = 128 << 20
LINUX = '489708e203ed3d24efdd7897fcb3f2d95a4dcd099ff056eb695b6943bc8c8e97'
TREES = '34111d7ff89198cff51277e9239782eeb48e76e83ede73fe4aeed6f22ccc90cb'


def check(ok, why):
    if not ok:
        raise ValueError(why)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def align(n, step):
    return (n + step - 1) // step * step


def unpack_gzip(blob, limit=64 << 20):
    stream = zlib.decompressobj(31)
    data = stream.decompress(blob, limit + 1)
    check(stream.eof and len(data) <= limit, 'Incomplete or oversized gzip stream')
    return data, stream.unused_data


def kernel_of(image, resident=False):
    """Only the header v1 layouts used by this port are accepted."""
    check(len(image) >= 2048 and image[:8] == b'ANDROID!', 'Missing Android boot header')
    size, _, rd_size, _, second, _, _, page, version = struct.unpack_from('<9I', image, 8)
    dtbo, _, header_size = struct.unpack_from('<IQI', image, 1632)
    check(version == 1 and header_size == 1648 and not (second or dtbo), 'Expected Android v1')
    if resident:
        check(page in (2048, PAGE) and rd_size in (0, 5), 'Unexpected resident layout')
    else:
        check(page == PAGE and rd_size == 0, 'Expected 4 KiB pages and no stock ramdisk')
    check(size > 0 and page + align(size, page) + align(rd_size, page) <= len(image),
          'Truncated boot image')
    kernel = image[page:page + size]
    start = page + align(size, page)
    ramdisk = image[start:start + rd_size]
    check(not ramdisk or ramdisk == b'dummy', 'Unexpected resident ramdisk')
    uid = hashlib.sha1(kernel + struct.pack('<I', size) + ramdisk + struct.pack('<3I', rd_size, 0, 0))
    check(image[576:608] == uid.digest().ljust(32, b'\0'), 'Boot header ID mismatch')
    return kernel


def inputs(stock_path, resident_path):
    check(stock_path.is_file() and stock_path.stat().st_size == PARTITION,
          'Supply a complete 128 MiB stock boot partition backup')
    check(resident_path.is_file() and resident_path.stat().st_size <= 64 << 20,
          'Supply a local resident recovery image')
    stock = stock_path.read_bytes()
    resident = resident_path.read_bytes()
    kernel = kernel_of(stock)
    check(kernel.startswith(b'UNCOMPRESSED_IMG') and len(kernel) >= 20, 'Expected stock Linux')
    n, = struct.unpack_from('<I', kernel, 16)
    linux, trees = kernel[20:20+n], kernel[20+n:]
    check(digest(linux) == LINUX and digest(trees) == TREES, 'Unsupported Linux or DTB set')
    check(struct.unpack_from('<QQQ', linux, 8) == (0x80000, 0x2e53000, 10), 'Linux placement')
    pos = 0
    for length in (497681, 499823, 499827, 497685, 173):
        check(struct.unpack_from('>2I', trees, pos) == (0xd00dfeed, length), 'DTB bounds')
        pos += length
    check(pos == len(trees), 'Unexpected data after stock DTBs')
    duet, tree = unpack_gzip(kernel_of(resident, resident=True), 0x1c4000)
    check(duet[56:60] == b'ARMd' and duet[64:72] == b'ODCF\x01\0\0\0' and
          struct.unpack_from('<QQQ', duet, 8) == (0, 0x1c4000, 10) and
          struct.unpack_from('<Q4I', duet, 96) == (0x9c000000, 1080, 2340, 1080, 32) and
          b'resident: flashboot and XNUP SHA-256 verified' in duet and
          b'resident installer only' not in duet and
          len(tree) >= 40 and struct.unpack_from('>II', tree) == (0xd00dfeed, len(tree)),
          'Expected a compatible Mi 9 resident OpenDuet entry')
    return stock, linux, trees, duet, digest(resident)


def make(parts, selector):
    stock, linux, trees, duet, resident_sha = parts
    pick = bytearray(selector)
    check(128 <= len(pick) <= 0x180000 and pick[56:60] == b'ARMd' and
          pick[64:72] == b'OPCK\x01\0\0\0', 'Selector bounds or signature')
    # Place OpenDuet past the full Linux runtime extent, including BSS.
    off, ram, flags = struct.unpack_from('<QQQ', linux, 8)
    darwin = align(SLOT + max(len(linux), ram), SLOT)
    span = darwin + struct.unpack_from('<Q', duet, 16)[0]
    check(span < 64 << 20 and darwin == 0x3200000, 'Unexpected memory extent')
    struct.pack_into('<QQQ', pick, 8, off, span, flags)
    struct.pack_into('<4sIQQQ', pick, 64, b'OPCK', 1, SLOT, darwin, len(linux))
    body = (bytes(pick).ljust(SLOT, b'\0') + linux).ljust(darwin, b'\0') + duet
    body = body.ljust(span, b'\0')
    # Match the gzip header of p10 even on hosts that set a different OS byte.
    compressed = gzip.compress(body, compresslevel=4, mtime=0)
    kernel = compressed[:9] + b'\x13' + compressed[10:] + trees
    header = bytearray(stock[:PAGE])
    struct.pack_into('<I', header, 8, len(kernel))
    # v1 includes the lengths of the empty ramdisk, second stage and recovery DTBO.
    boot_id = hashlib.sha1(kernel + struct.pack('<4I', len(kernel), 0, 0, 0)).digest()
    header[576:608] = boot_id.ljust(32, b'\0')
    image = bytes(header) + kernel.ljust(align(len(kernel), PAGE), b'\0')
    check(len(image) < PARTITION and len(image) % PAGE == 0, 'Boot image size')
    check(image[:8] == stock[:8] and image[12:576] == stock[12:576] and
          image[608:PAGE] == stock[608:PAGE], 'Stock metadata changed')
    raw, coda = unpack_gzip(kernel_of(image))
    check(raw == body and len(raw) == span and coda == trees and
          raw[SLOT:SLOT+len(linux)] == linux and raw[darwin:darwin+len(duet)] == duet,
          'Boot image round trip failed')
    meta = dict(boot=digest(image), bytes=len(image), stock=digest(stock), linux=digest(linux),
                trees=digest(trees), resident=resident_sha, duet=digest(duet), linux_offset=SLOT,
                linux_memory=ram, duet_offset=darwin, memory_extent=span, selector=digest(pick))
    return image, meta
