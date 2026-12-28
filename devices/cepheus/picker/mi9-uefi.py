#!/usr/bin/env python3
"""Build a Mi 9 p10 Android and Darwin picker from local inputs, offline."""

import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess as sp

HERE = Path(__file__).resolve().parent
kit = runpy.run_path(str(HERE / 'mi9-dual.py'))
check, digest = kit['check'], kit['digest']
PIN = 'fd4f040875bcaebe83d7922938510114214c5f56'
REPO = 'https://github.com/shimoku74/arm64-opencore'


def once(s, old, new):
    check(s.count(old) == 1, old)
    return s.replace(old, new)


def compile_pick(out, args):
    from elftools.elf.elffile import ELFFile

    origin = args.opencore / 'boot/opencore/Platform/OpenPick'
    revision = sp.check_output(['git', '-C', args.opencore, 'rev-parse', 'HEAD'], text=True)
    check(revision.strip() == PIN, f'Expected arm64-opencore revision {PIN}')
    source = (origin / 'OpenPick.S').read_bytes()
    script = (origin / 'OpenPick.ld').read_bytes()
    check(digest(source) == '6f36c0f7099a0400e041b6f3a01bd48ede5203251f9fda6b88f84dd2c8cc630a', 'OpenPick.S')
    check(digest(script) == '43d8b45edcc88e289e6383c3a0742d46f66f3625c6156913a21ec97b09983fa7', 'OpenPick.ld')
    # Keep upstream's OPCK header, ABI and jump sequence. This phone has
    # a real recovery partition; do not infer an OS from force_normal_boot.
    src = source.decode()
    head = src[src.index('\t.section .text.head'):src.index('\tcbz\tx0, to_android')]
    tail = src[src.index('to_darwin:'):src.index('\tbr\tx4')+len('\tbr\tx4')]
    bridge = r'''    mov x19, sp
    adr x9, _head
    add x9, x9, #0x1f0, lsl #12
    mov sp, x9
    bl mi9_menu
    mov sp, x19
    cmp w0, #1
    b.ne to_android
'''
    banner = f'/* OpenPick, shimoku74/arm64-opencore {PIN} with Mi 9 volume picker. */\n'
    src = banner + head + bridge + tail + r'''
    .balign 16
_image_end:
    .section .rodata.art,"a"
    .balign 8
    .global artwork, artwork_end
artwork:
    .incbin "mi9-art.bin"
artwork_end:
'''
    (out / 'OpenPick.S').write_text(src)
    ld = once(script.decode(), '*(.text .text.*)', '*(.text .text.*) *(.rodata .rodata.*)')
    (out / 'OpenPick.ld').write_text(ld)
    for name in ('mi9-uefi.c', 'mi9-uefi-keys.h', 'mi9-uefi-fdt.h', 'mi9-uefi-render.c'):
        shutil.copyfile(HERE / name, out / name)
    generate = runpy.run_path(str(HERE / 'mi9-uefi-art.py'))['generate']
    generate(out, args.clang, args.art_dir, args.font, args.font_index)
    cc = [args.clang, '--target=aarch64-none-elf', '-c']
    sp.run(cc + ['OpenPick.S', '-o', 'entry.o'], cwd=out, check=True)
    sp.run(cc + ['-Os', '-std=c11', '-ffreestanding', '-fpie', '-fno-builtin',
                 '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
                 '-mgeneral-regs-only', '-mstrict-align', '-fno-jump-tables', '-Wall',
                 '-Wextra', '-Werror', '-fstack-usage', 'mi9-uefi.c', '-o', 'menu.o'],
           cwd=out, check=True)
    linker = [args.zig, 'ld.lld'] if args.zig else [args.ld]
    sp.run(linker + ['-T', 'OpenPick.ld', '-o', 'picker.elf', 'entry.o', 'menu.o'],
           cwd=out, check=True)
    with (out / 'picker.elf').open('rb') as f:
        elf = ELFFile(f)
        check(elf['e_machine'] == 'EM_AARCH64' and elf['e_entry'] == 0 and elf.little_endian,
              'Unexpected ELF target')
        check(not any(s['sh_type'] in ('SHT_REL', 'SHT_RELA') and s['sh_size']
                      for s in elf.iter_sections()), 'Unexpected relocations')
        alloc = [s.name for s in elf.iter_sections() if s['sh_flags'] & 2 and s['sh_size']]
        check(alloc == ['.text'], f'Unexpected allocations: {alloc}')
        return elf.get_section_by_name('.text').data()


def build(args):
    parts = kit['inputs'](args.stock, args.resident)
    out = args.dest.resolve()
    out.mkdir(mode=0o700, parents=True, exist_ok=False)
    blob = compile_pick(out, args)
    image, meta = kit['make'](parts, blob)
    meta.update(upstream=PIN, repository=REPO, picker_bytes=len(blob),
                artwork='local' if args.art_dir else 'portable',
                sources={p.name: digest(p.read_bytes()) for p in sorted(out.iterdir())
                         if p.suffix in ('.h', '.c', '.ld', '.S', '.bin')})
    (out / 'boot.img').write_bytes(image)
    (out / 'manifest.json').write_text(json.dumps(meta, indent=2) + '\n')
    print(f"{meta['boot']}  boot.img ({len(image)} bytes)")


def executable(value):
    path = shutil.which(value)
    if not path:
        raise argparse.ArgumentTypeError(f'Cannot find executable {value}')
    # Preserve the ld.lld symlink name so LLVM chooses its ELF driver.
    return os.path.abspath(path)


if __name__ == '__main__':
    os.umask(0o077)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('dest', type=Path, help='new private output directory')
    ap.add_argument('--stock', required=True, type=Path, help='complete stock boot backup')
    ap.add_argument('--resident', required=True, type=Path, help='resident OpenDuet recovery.img')
    ap.add_argument('--opencore', required=True, type=Path, help=f'local {REPO} at {PIN}')
    ap.add_argument('--art-dir', type=Path, help='optional directory with three local PNGs')
    ap.add_argument('--font', type=Path, help='font file for local artwork')
    ap.add_argument('--font-index', type=int, default=10, help='local font face (default 10)')
    ap.add_argument('--clang', type=executable, default='clang')
    linker = ap.add_mutually_exclusive_group()
    linker.add_argument('--ld', type=executable, help='ELF linker (default ld.lld)')
    linker.add_argument('--zig', type=executable, help='use Zig ld.lld')
    args = ap.parse_args()
    if bool(args.art_dir) != bool(args.font):
        ap.error('Supply --art-dir and --font together')
    if not (args.ld or args.zig):
        args.ld = shutil.which('ld.lld')
        if not args.ld:
            ap.error('Supply --ld or --zig')
    try:
        build(args)
    except (OSError, ValueError, sp.CalledProcessError) as error:
        ap.error(str(error))
