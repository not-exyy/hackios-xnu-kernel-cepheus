"""Bind an otherwise read-only Mi 9 RAM loader to one resident package.

Call apply on private copies immediately after venus-loader.py. The returned
'pieces' list is in wire order. Stage data[offset:offset+bytes], then issue
'oem resident-write N'. The last piece is always the 4096-byte header.
No host-side device access here.
"""
from hashlib import sha256
from pathlib import Path
import runpy
import struct

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE / 'venus-loader.py'))
ARCHIVE = runpy.run_path(str(HERE / 'venus-loader-archive.py'))
once = BASE['once']
FIRST, LIMIT = 2042368, 2075136
BLOCK, CHUNK = 4096, 2 << 20
HEADER = struct.Struct('<8sQQ32s32s')


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def validate(data):
    require(type(data) is bytes and BLOCK < len(data) <= (LIMIT-FIRST)*BLOCK and not len(data) % BLOCK,
            'Expect aligned MI9UFS01 image inside the 128 MiB package area')
    magic, fl, xn, fh, xh = HEADER.unpack_from(data)
    require(magic == b'MI9UFS01' and not any(data[HEADER.size:BLOCK]), 'Unexpected header')
    require(fl and not fl % BLOCK and 8 < xn <= 64 << 20 and BLOCK + fl + xn < len(data), 'Image sizes')
    start = BLOCK + fl
    end = start + xn
    boot = end + (-end % BLOCK)
    require(sha256(data[BLOCK:start]).digest() == fh and sha256(data[start:end]).digest() == xh,
            'Flash or XNUP does not match the resident header')
    require(data[start:start+4] == b'XNUP' and not any(data[end:boot]), 'XNUP format or padding')
    image = data[boot:]
    require(len(image) >= BLOCK and image[:8] == b'ANDROID!' and struct.unpack_from('<II', image, 36) == (2048, 1),
            'Expect a copy of the Mi 9 Android boot image v1')
    size = 2048 + sum((struct.unpack_from('<I', image, at)[0] + 2047) & ~2047 for at in (8, 16, 24, 1632))
    require(size > 2048 and size + (-size % BLOCK) == len(image) and not any(image[size:]), 'Boot image padding')


def pieces(data):
    validate(data)
    for offset in [*range(BLOCK, len(data), CHUNK), 0]:
        chunk = data[offset:offset + (CHUNK if offset else BLOCK)]
        yield dict(offset=offset, bytes=len(chunk), sha256=sha256(chunk).hexdigest())


def common(count, n, digest):
    return ARCHIVE['ufs']['profile_header']() + f"""#define RI_FIRST {FIRST}ULL
#define RI_BLOCK {BLOCK}u
#define RI_CHUNK {CHUNK}u
#define RI_BYTES {n}u
#define RI_COUNT {count}u
#define RI_ID "{digest[:32]}"
#define RI_GPT        0x8000000000009101ULL
#define RI_NOT_EMPTY  0x8000000000009102ULL
#define RI_BODY       0x8000000000009103ULL
#define RI_DIGEST     0x8000000000009104ULL
#define RI_WRITE      0x8000000000009105ULL
#define RI_FLUSH      0x8000000000009106ULL
#define RI_READBACK   0x8000000000009107ULL

static uint64_t ri_lba(unsigned i)
{{
	return i == RI_COUNT - 1 ? RI_FIRST : RI_FIRST + 1 + i * (RI_CHUNK / RI_BLOCK);
}}

static unsigned ri_size(unsigned i)
{{
	if (i == RI_COUNT - 1) return RI_BLOCK;
	unsigned left = RI_BYTES - RI_BLOCK - i * RI_CHUNK;
	return left < RI_CHUNK ? left : RI_CHUNK;
}}
"""


def bindings(gpt, records):
    rows = []
    for at in range(BLOCK, 5*BLOCK, BLOCK):
        rows.append('{' + ','.join(f'[{i}]={b}' for i, b in enumerate(gpt[at:at+BLOCK]) if b) + '},')
    digests = []
    for piece in records:
        words = struct.unpack('>8I', bytes.fromhex(piece['sha256']))
        digests.append('{' + ','.join(f'0x{x:08x}' for x in words) + '},')
    return ('static const uint8_t va_gpt[4][4096] = {\n' + '\n'.join(rows) + '\n};\n' +
            'static const uint32_t ri_hashes[][8] = {\n' + '\n'.join(digests) + '\n};\n')


def patch_duet(source):
    # Reuse the archive profile's EFI wiring only. Replace both its C policy
    # fragments in their entirety. No archive slot, board grants or log writer.
    old = (HERE / 'venus-loader-archive.h').read_text().split('/* VA_AFTER_IO */')
    new = (HERE / 'resident-install-duet.h').read_text().split('/* VA_AFTER_IO */')
    require(len(old) == len(new) == 2, 'Unexpected C fragments')
    source = ARCHIVE['patch_duet'](source)
    for a, b in zip(old, new):
        source = once(source, a, b)
    source = once(source, 'venus-archive-bindings.h', 'venus-resident-bindings.h')
    # Reject UPIU overflow/underflow and nonzero residual transfer counts.
    before = '|| r[6] != 0 || r[7] != 0) {'
    return once(source, before, '|| r[6] != 0 || r[7] != 0 || (r[1] & 0x60) || be32(r + 12)) {')


def patch_rx2(source):
    before = '\thost_last_cmd = READ_SYSREG(CNTVCT_EL0);\n\n\t{'
    source = once(source, before, before[:-1] + 'if (ri_command(cmd, busy)) return;\n\t{')
    source = once(source, 'total == 0 || total > limit)', 'total == 0 || total > limit || total != ri_size(ri_index))')
    before = '\t\t\tif (got == total) {\n'
    source = once(source, before, before + '\t\t\t\tri_downloaded = total;\n')
    return '#include "venus-resident-rx2.h"\n' + source


def apply(od: Path, rx: Path, data: bytes):
    records = list(pieces(data))
    digest = sha256(data).hexdigest()
    require(ARCHIVE['ufs']['GPT_SHA256'], 'Set CEPHEUS_UFS_PROFILE with a pinned GPT')
    gpt = ARCHIVE['ufs']['GPT_PATH'].read_bytes()
    require(len(gpt) == 5 * BLOCK and sha256(gpt).hexdigest() == ARCHIVE['ufs']['GPT_SHA256'], 'Unexpected GPT')
    duet, commands = od / 'OpenDuet.c', rx / 'src/commands.c'
    a = BASE['checked'](duet, BASE['DUET'] / 'OpenDuet.c',
                        'cc3bacef1aa36b4ce545b871dbc47c1f257d72d82fafc49e0375a1a0e54ae92d')
    b = BASE['checked'](commands, BASE['RX2'] / 'src/commands.c',
                        '9652b648011d2c84439c3fc90f8b692f672377abfc350f508ba8a1f5b4b73907')
    a, b = patch_duet(a), patch_rx2(b)
    prefix = common(len(records), len(data), digest)
    with (od / 'venus-resident-bindings.h').open('x') as out:
        out.write(prefix + bindings(gpt, records))
    with (rx / 'src/venus-resident-rx2.h').open('x') as out:
        out.write(prefix + (HERE / 'resident-install-rx2.h').read_text())
    duet.write_text(a)
    commands.write_text(b)
    return dict(first_block=FIRST, end_block_exclusive=FIRST + len(data) // BLOCK,
                block_bytes=BLOCK, chunk_bytes=CHUNK, pieces=records, sha256=digest,
                gpt_sha256=sha256(gpt).hexdigest(), bytes=len(data),
                operation='zero sectors, SHA256, FUA, flush, readback, header last')
