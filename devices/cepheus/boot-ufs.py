#!/usr/bin/env python3
"""Boot the UFS-backed System from RAM. An explicit option permits var_store archives."""
import argparse
from hashlib import sha256
import json
import pathlib
import re
import struct
import subprocess
import tempfile
import time

import ufs_var


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kit', type=pathlib.Path)
    parser.add_argument('--seconds', type=int, default=300, help='return timer; 0 keeps running')
    parser.add_argument('--serial')
    parser.add_argument('--out', type=pathlib.Path)
    parser.add_argument('--write-var-store', action='store_true', help='use the verified archive-only RX2 for /private/var')
    args = parser.parse_args()
    if args.seconds < 0:
        parser.error('--seconds must be nonnegative')
    kit = args.kit.resolve()
    proof = json.loads((kit / 'ufs-install-proof.json').read_text())
    if not proof.get('readback_matches') or not proof.get('gpt_unchanged_after_write'):
        raise SystemExit('A successful full UFS readback is required before boot.')
    for name in ('kernel.macho', 'root.apfs', 'flashboot.apfs', 'identity.bin', 'platform.bin',
                 'cepheus-ufs-loader.img', 'bootargs.txt', 'gpt-install.bin'):
        if not (kit / name).is_file():
            raise SystemExit(f'Missing kit file: {name}')
    words = (kit / 'bootargs.txt').read_text().split()
    required = ('ufs=2', 'root_apfs=ufs_darwin', 'bootcpu=7', 'ufs_write=' + str(int(args.write_var_store)))
    if args.write_var_store:
        required += ('ufs_native=0', 'var_store=1')
        if any(word.startswith(('var_apfs=', 'var_store_keychain=', 'var_store_skip=')) for word in words):
            raise SystemExit('The archive-only profile requires the normal var_store format')
        manifest = json.loads((kit / 'manifest.json').read_text())
        for name, row in manifest['files'].items():
            data = (kit / name).read_bytes()
            if len(data) != row['bytes'] or sha256(data).hexdigest() != row['sha256']:
                raise SystemExit(f'Archive profile artifact differs: {name}')
        if (manifest.get('storage_write') != {'first': ufs_var.FIRST, 'end': ufs_var.END} or
                manifest['files']['cepheus-ufs-loader.img']['sha256'] not in ufs_var.LOADER_SHA256S or
                manifest['files']['gpt-install.bin']['sha256'] != ufs_var.GPT_SHA256 or
                not 0 < proof['readback_bytes'] <= proof['system_window_end_block_exclusive'] * ufs_var.BLOCK < ufs_var.FIRST):
            raise SystemExit('Expected the verified archive-only loader and nonoverlapping System')
    for word in required:
        prefix = word.split('=', 1)[0] + '='
        if [item for item in words if item.startswith(prefix)] != [word]:
            raise SystemExit(f'Missing or conflicting UFS argument: {word}')
    if any(re.match(r'loader_return_after=|epoch=', word) for word in words):
        raise SystemExit('The profile must not contain a timer or epoch.')
    out = (args.out or kit / 'run-latest').resolve()
    out.mkdir(parents=True, exist_ok=True)
    serial = args.serial
    if not serial:
        devices = subprocess.check_output(['fastboot', 'devices'], text=True).splitlines()
        serials = [line.split()[0] for line in devices if line.split()]
        if len(serials) != 1:
            raise SystemExit('Connect one device or supply --serial.')
        serial = serials[0]

    def fb(*command, timeout=30):
        p = subprocess.run(['fastboot', '-s', serial, *command], capture_output=True, timeout=timeout)
        text = (p.stdout + p.stderr).decode(errors='replace')
        if p.returncode:
            raise RuntimeError(text)
        with (out / 'transport.log').open('a') as f:
            f.write(text)
        return text

    product = fb('getvar', 'product')
    if 'product: cepheus' in product:
        if serial != proof['device_serial']:
            raise SystemExit('The installed UFS proof belongs to a different device.')
        fb('boot', str(kit / 'cepheus-ufs-loader.img'))
        serial = 'xnuloader'
        for _ in range(30):
            try:
                if 'board: cepheus' in fb('getvar', 'board', timeout=2):
                    break
            except subprocess.TimeoutExpired:
                pass
            time.sleep(1)
        else:
            raise SystemExit('UFS loader did not appear.')
    elif 'product: xnuloader' not in product:
        raise SystemExit('Expected cepheus Fastboot or xnuloader.')
    elif args.write_var_store:
        raise SystemExit('Load the exact archive-only image from stock Fastboot for a writable boot.')
    if 'board: cepheus' not in fb('getvar', 'board'):
        raise SystemExit('The loader is not configured for cepheus.')
    fb('oem', 'gpt', '0')
    fb('get_staged', str(out / 'gpt-current.bin'))
    if (out / 'gpt-current.bin').read_bytes() != (kit / 'gpt-install.bin').read_bytes():
        raise SystemExit('GPT differs from the verified UFS installation.')
    if args.write_var_store:
        with tempfile.TemporaryDirectory(dir=out) as scratch:
            data_file = pathlib.Path(scratch) / 'data.bin'

            def read_at(offset, size):
                fb('oem', 'darwin-read', '0', f'{offset:x}', f'{size:x}')
                fb('get_staged', data_file)
                return data_file.read_bytes()

            slots = ufs_var.audit_slots(read_at)
            for name, offset in (('system-superblock', 0), ('before-window', ufs_var.FIRST - ufs_var.BLOCK),
                                 ('after-window', ufs_var.END)):
                data = read_at(offset, ufs_var.BLOCK)
                if len(data) != ufs_var.BLOCK:
                    raise ValueError(f'Incomplete preflight read: {name}')
                (out / (name + '.bin')).write_bytes(data)
        (out / 'var-slots-before.json').write_text(json.dumps(slots, indent=2) + '\n')
    command_line = f'loader_return_after={args.seconds} epoch={int(time.time())} ' + ' '.join(words)

    def entry(name, data):
        return struct.pack('<16sII', name.encode(), len(data), 0) + data + bytes(-len(data) % 16)

    body = b''.join(entry(name, (kit / file).read_bytes()) for name, file in
                    [('kernel', 'kernel.macho'), ('ramdisk', 'root.apfs'),
                     ('identity', 'identity.bin'), ('platform', 'platform.bin')])
    body += entry('cmdline', command_line.encode() + b'\0') + bytes(24)
    (out / 'run.xnup').write_bytes(struct.pack('<4sI', b'XNUP', len(body)) + body)
    (out / 'bootargs.txt').write_text(command_line + '\n')
    # Only the 4 MiB bootstrap lives in RAM. The system is read from darwin.
    fb('oem', 'ramdisk', 'none')
    fb('oem', 'ramdisk')
    fb('stage', str(kit / 'flashboot.apfs'))
    fb('stage', str(out / 'run.xnup'))
    fb('oem', 'run')
    (out / 'started.txt').write_text(str(time.time()))
    print(f'UFS boot started; return timer {args.seconds}s. Evidence directory: {out}', flush=True)


if __name__ == '__main__':
    main()
