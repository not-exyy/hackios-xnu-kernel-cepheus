#!/usr/bin/env python3
"""Build a Mi 9 Venus RAM image. Storage is read-only unless --archive-slot is set."""
import argparse
import gzip
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PORT = HERE.parents[2] / 'build/cepheus-a640-vayu-port'
DUET = Path(os.environ.get('CEPHEUS_DUET_DIR', PORT / 'offline-openduet-metal-20261220'))
RO = Path(os.environ.get('CEPHEUS_RX2_DIR', PORT / 'offline-upstream-20261215/rx2/ro'))
IMAGE = 'cepheus-ufs-loader.img'


def require(value, message):
    if not value:
        raise ValueError(message)


def digest(data):
    return sha256(data).hexdigest()


def pin(path, expected):
    data = path.read_bytes()
    require(digest(data) == expected, f'Unexpected input {path}')
    return data


def sources(folder):
    return {p.relative_to(folder).as_posix(): digest(p.read_bytes()) for p in sorted(folder.rglob('*'))
            if p.suffix in ('.h', '.c', '.S', '.ld') and p.is_file()}


def flatten(path):
    # Equivalent to llvm-objcopy -O binary with allocated .bss emitted as zeroes.
    from elftools.elf.elffile import ELFFile
    with path.open('rb') as f:
        elf = ELFFile(f)
        require(elf['e_machine'] == 'EM_AARCH64' and elf['e_type'] == 'ET_DYN' and
                elf['e_entry'] == 0 and elf.little_endian, "Unexpected OpenDuet ELF")
        bss = elf.get_section_by_name('.bss')
        end = bss['sh_addr'] + bss['sh_size']
        require(0 < end <= 16 << 20 and bss['sh_type'] == 'SHT_NOBITS', "Unexpected bss")
        image = bytearray((end + 4095) & ~4095)
        last = 0
        for s in sorted(elf.iter_sections(), key=lambda s: s['sh_addr']):
            if not (s['sh_flags'] & 2) or not s['sh_size']:
                continue
            start = s['sh_addr']
            require(last <= start < end and start + s['sh_size'] <= end, "Overlapping ELF sections")
            last = start + s['sh_size']
            if s['sh_type'] != 'SHT_NOBITS':
                require(len(s.data()) == s['sh_size'], "Bad ELF data")
                image[start:last] = s.data()
        require(image[56:60] == b'ARMd' and image[64:68] == b'ODCF', 'Bad OpenDuet headers')
        return bytes(image)


def build(tmp, zig, control, archive_slot=None, archive_backup=None, *, resident=None, install=None):
    require(sum((bool(control), archive_slot is not None, resident is not None, install is not None))<=1,
            'Choose exactly one loader profile')
    extra = None
    require(not control or archive_slot is None, "No archive profile for the control build")
    require(archive_backup is None or archive_slot is not None, "Choose an archive slot")
    boards = RO / 'boards'
    archive = None
    rx = tmp / 'rx2'
    od = tmp / 'OpenDuet'
    original = json.loads(pin(DUET / 'package-proof.json',
        '843246a630cdb33d6eb66e4da2e0e6c2824fbf2f5e06c0976925c6bbb0ca3e20'))
    policy = json.loads(pin(RO / 'manifest.json',
        'cc2005b1351b764b98161ea15f1790f88b9dc7cf8be52741ee92b1f2e785ff8d'))
    script = DUET / 'build-ram-kit.py'
    pin(script, '2d3ab412becb7b0fa7568d4cc47c2fc1d226220bebf869d138095462f4e31cb1')
    env = runpy.run_path(str(script))
    duet, boot = env['duet'], env['boot']
    dtb, entries = env['inputs']()
    require(policy['policy'] == {'mode': 'read-only'} and policy['persist_logs'] is False
            and policy['profile'] == 'ro', "Read-only RX2 required")
    pin(RO / 'boards/platforms.h', policy['platforms_sha256'])
    require(b'.own =' not in (RO / 'boards/platforms.h').read_bytes(), "Writable ranges in platform")
    shutil.copytree(duet.SOURCE, od)
    shutil.copytree(RO / 'rx2', rx, ignore=shutil.ignore_patterns('*.obj', '*.efi'))
    require(sources(rx) == policy['sources'] and sources(od) == original['source_sha256'], "Wrong input trees")
    if not control:
        runpy.run_path(str(HERE / 'venus-loader.py'))['apply'](od, rx)
    rx_edits = {'src/run.c', 'src/commands.c'}
    if archive_slot is not None:
        extension = runpy.run_path(str(HERE / 'venus-loader-archive.py'))
        boards, archive = extension['apply'](od, rx, archive_slot, archive_backup, pin)
        rx_edits.add('src/ufs_service.c')
    if resident is not None:
        flash,xnup=resident
        boards,archive=runpy.run_path(str(HERE/'resident-gallery.py'))['apply'](od,rx)
        extra=runpy.run_path(str(HERE/'resident-rx2.py'))['apply'](od,rx,flash,xnup)
        rx_edits.update(('src/ufs_service.c','loader.c'))
    if install is not None:
        extra=runpy.run_path(str(HERE/'resident-install.py'))['apply'](od,rx,install)
    for folder, hashes, allowed in ((rx, policy['sources'], rx_edits),
                                     (od, original['source_sha256'], {'OpenDuet.c'})):
        current = sources(folder)
        for name, old in hashes.items():
            require(name in allowed or current.get(name) == old, f'Unrelated change to {name}')
        for name in set(current) - set(hashes):
            require(Path(name).name.startswith('venus-') and name.endswith('.h'), 'Unexpected source')
    def run(cwd, *args):
        subprocess.run(args, cwd=cwd, check=True)
    run(rx, 'clang', '--target=aarch64-unknown-windows', '-ffreestanding', '-fno-builtin',
        '-fno-stack-protector', '-fshort-wchar', '-mgeneral-regs-only', '-O1', '-Wall', '-Wextra',
        '-Werror', '-Wno-unused-parameter', '-I'+str(boards), '-DA640_GPU_LEASE_SECONDS=300',
        '-DHAKIOS_PERSIST_LOGS=0', '-c', 'loader.c', '-o', 'loader.obj')
    run(rx, zig, 'lld-link', '/subsystem:efi_application', '/entry:efi_main', '/nodefaultlib',
        '/base:0xA1000000', '/Brepro', '/out:loader.efi', 'loader.obj')
    loader = (rx / 'loader.efi').read_bytes()
    require(loader[:2] == b'MZ','Expected EFI')
    if install is None:
        require((b'venus-pil' in loader) == (not control), 'Missing RX2 handoff')
        require((b'oem venus' in loader) == (not control), 'Unexpected RX2 recording command set')
        require(b'oem resident-write' not in loader, 'Installer in runtime')
    else:
        require(b'oem resident-write' in loader, 'Missing installation protocol')
    objects = []
    for src in ('OpenDuet.S', 'OpenDuet.c', 'Board.S'):
        run(od, 'clang', *duet.FLAGS, '-c', src, '-o', src+'.o')
        objects.append(src+'.o')
    run(od, zig, 'ld.lld', '-pie', '--no-dynamic-linker', '-z', 'norelro', '-T', 'OpenDuet.ld',
        '-o', 'OpenDuet.elf', *objects)
    raw = flatten(od / 'OpenDuet.elf')
    entries[0] = ('loader.efi', loader)
    payload = boot.payload(entries, usb=True)
    duet.check_payload(payload)
    epoch, flags = original['epoch'], original['odcf_flags']
    require(flags == 2, "Require GPU handoff")
    configured = duet.configure(raw, env['FB'], len(payload), flags=flags, epoch=epoch)
    blob = configured + payload + bytes(-len(payload) % 16)
    image = boot.android_image(gzip.compress(blob, 6, mtime=0) + dtb, header_version=1, page=2048)
    header = env['verify_image'](image, configured, dtb, payload, entries, flags, epoch)
    result = dict(ram_load_only=True, storage='read-only', control=control, odcf_flags=flags, epoch=epoch,
                  header=header, source_sha256=sources(od), rx2_sources=sources(rx), sha256=dict(
                  boot_image=digest(image), duet_source_build=digest(raw), duet_configured=digest(configured),
                  local_rx2=digest(loader), board_dtb=digest(dtb), usb_driver=digest(entries[2][1]),
                  payload=digest(payload)))
    if archive is not None:
        if resident is None:
            require(b'oem darwin-read ' in loader and b'oem gpt ' in loader, 'Missing RX2 audit commands')
        result.update(storage='var_store', archive=archive)
    if resident is not None:
        result.update(ram_load_only=False,resident=extra)
    if install is not None:
        result.update(storage='resident-install',install=extra)
    return image, result


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--zig', type=Path, required=True)
    cli.add_argument('--control', action='store_true', help='compile unmodified sources, no image exported')
    cli.add_argument('--archive-slot', type=int, choices=(0, 1),
                     help='allow a single save to the inactive slot, initially slot 0')
    cli.add_argument('--archive-backup', type=Path,
                     help='directory containing both freshly audited archive-N.bin files')
    cli.add_argument('--out', type=Path)
    opt = cli.parse_args()
    require(opt.control == (opt.out is None), "Choose --control or --out")
    with tempfile.TemporaryDirectory() as work:
        image, result = build(Path(work), opt.zig.resolve(strict=True), opt.control,
                              opt.archive_slot, opt.archive_backup)
    print(result['sha256'])
    if opt.out:
        opt.out.mkdir(exist_ok=False)
        (opt.out / IMAGE).write_bytes(image)
        (opt.out / 'openduet.json').write_text(json.dumps(result, indent=2, sort_keys=True)+'\n')
