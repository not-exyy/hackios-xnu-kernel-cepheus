"""Bind a private Venus RX2 copy to one Mi 9 GPT, flashboot image and XNUP."""
from hashlib import sha256
from pathlib import Path
import runpy
import struct

HERE = Path(__file__).resolve().parent
VENUS = runpy.run_path(str(HERE / 'venus-loader.py'))
GPT = runpy.run_path(str(HERE.parent / 'ufs_var.py'))['GPT_SHA256']
LOADER = 'ccdf3ccab95bcb85d7c986518ca8dfbe17311c3059f8c356c591986b396d0ea0'
ONCE = VENUS['once']


def check_xnup(data):
    if not 8 <= len(data) <= (63 << 20) or data[:8] != struct.pack('<4sI', b'XNUP', len(data)-8):
        raise ValueError('Wrong XNUP size or magic')
    off = 8
    for name in (b'kernel', b'ramdisk', b'identity', b'platform', b'cmdline'):
        if off + 24 > len(data):
            raise ValueError('Short XNUP')
        tag, size, flags = struct.unpack_from('<16sII', data, off)
        off += 24
        if tag != name.ljust(16, b'\0') or flags or not size or off + size > len(data):
            raise ValueError(f'Unexpected XNUP entry, wanted {name!r}')
        if name == b'platform' and data[off:off+size] != b'cepheus\0':
            raise ValueError('Only cepheus is supported')
        if name == b'cmdline':
            cmd = data[off:off+size]
        off += (size + 15) & ~15
    if data[off:] != bytes(24) or not cmd.endswith(b'\0') or b'\0' in cmd[:-1]:
        raise ValueError('Unexpected XNUP tail')
    args = cmd[:-1].decode('ascii').split(' ')
    for arg in ('loader_return_after=0', 'bootcpu=7', 'ufs=2', 'ufs_native=0',
                'root_apfs=ufs_darwin', 'gpu_lease_renew=1', 'adreno_native=7'):
        key = arg.split('=')[0] + '='
        if [word for word in args if word.startswith(key)] != [arg]:
            raise ValueError(f'Resident RX2 requires {arg}')
    if sum(word.count('loader_return_after=') for word in args) != 1:
        raise ValueError('Ambiguous kernel budget')


def bindings(flash, xnup):
    if (len(flash) < 4096 or len(flash) % 4096 or
            flash[32:48] != struct.pack('<4sIQ', b'NXSB', 4096, len(flash)//4096)):
        raise ValueError('Expected a block-aligned flashboot APFS container')
    check_xnup(xnup)
    if 4096 + len(flash) + ((len(xnup)+4095) & ~4095) > (2075136-2042368)*4096:
        raise ValueError('Images exceed the resident window')
    if not GPT:
        raise ValueError('Set CEPHEUS_UFS_PROFILE to a verified local profile')
    hashes = dict(gpt=bytes.fromhex(GPT), flash=sha256(flash).digest(), xnup=sha256(xnup).digest())
    header = struct.pack('<8sQQ32s32s', b'MI9UFS01', len(flash), len(xnup),
                         hashes['flash'], hashes['xnup']).ljust(4096, b'\0')
    hashes['header'] = sha256(header).digest()
    source = (f'#define RESIDENT_FLASH_SIZE {len(flash)}ULL\n'
              f'#define RESIDENT_XNUP_SIZE {len(xnup)}ULL\n')
    for key, digest in hashes.items():
        values = ','.join(f'0x{x:02x}' for x in digest)
        source += f'static const uint8_t resident_{key}_hash[32] = {{{values}}};\n'
    return source, {key: value.hex() for key, value in hashes.items()}


# The resident image can run only the verified pair, once. Keep the existing
# live protocol, but no downloads, raw storage access, extra runs or ARC commands.
DIAGNOSTICS = '''\tif (!(starts_with(cmd, "getvar:") || str_eq(cmd, "upload") ||
\t    str_eq(cmd, "oem stop") || str_eq(cmd, "oem log") ||
\t    str_eq(cmd, "oem screenshot") || str_eq(cmd, "oem venus") ||
\t    (!busy && str_eq(cmd, "reboot")))) {
\t\tfb_reply("FAIL", "resident diagnostics only");
\t\treturn;
\t}
'''


def apply(od, rx, flash: bytes, xnup: bytes):
    """Apply after venus-loader.py and any gallery binding. Only loader.c is edited."""
    od, rx = Path(od), Path(rx)
    target = rx / 'loader.c'
    source = VENUS['checked'](target, VENUS['RX2'] / 'loader.c', LOADER)
    if target.stat().st_nlink != 1:
        raise ValueError('Expected a private RX2 copy')
    if 'vp.verified = vp_verify(' not in (od / 'OpenDuet.c').read_text():
        raise ValueError('Apply Venus first')
    commands = (rx / 'src/commands.c').read_text()
    if commands != VENUS['patch_commands']((VENUS['RX2'] / 'src/commands.c').read_text()):
        raise ValueError('Expected Venus diagnostics')
    anchor = '\thost_last_cmd = READ_SYSREG(CNTVCT_EL0);'
    commands = ONCE(commands, anchor+'\n\n\t{', DIAGNOSTICS+anchor+'\n\n\t{')
    source = ONCE(source, '#include "src/commands.c"', commands)
    definitions, digests = bindings(flash, xnup)
    before = 'efi_status EFIAPI\nefi_main('
    source = ONCE(source, before, definitions + (HERE / 'resident-rx2.h').read_text() + '\n' + before)
    tail = source[source.index('\tint have_payload = parse_payload(&pi, 0);'):]
    source = ONCE(source, tail, '\tresident_start(&pi);\n\treturn 0;\n}\n')
    target.write_text(source)
    return digests
