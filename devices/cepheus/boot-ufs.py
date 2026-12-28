#!/usr/bin/env python3
"""Boot the UFS-backed System from RAM. An explicit option permits var_store archives."""
import argparse
from hashlib import sha256
import json
import pathlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
import zlib

import ufs_var

CAMERA_BOOTSTRAP = '650fe26913d7f53852de723d12b232a532f51b821bc7f66408657be27ddd94b2'
VENUS_RX2 = '36ecbd81d81ae179eac36538ee026f5d88822dfb1a8ac26df4747a882bc5f179'
MI9_PROOF = os.environ.get('CEPHEUS_PROOF_SHA256')
MI9_SERIAL = os.environ.get('FASTBOOT_SERIAL')
MAX_CAMERA_RECOVERIES = 8


class CameraStageStall(RuntimeError):
    """macOS reported a failed fastboot stage write, before oem run."""


def camera_recovery_profile(kit, out, args, serial, words):
    """Only arm recovery for a fresh stock launch by one of the two Camera runners."""
    if (sys.platform != 'darwin' or args.write_var_store or args.seconds != 0 or not MI9_SERIAL or serial != MI9_SERIAL
            or not {'ufs_write=0', 'ufs_native=0', 'ufs=2', 'root_apfs=ufs_darwin', 'cam=5', 'cam_rear=1',
                    'venus_probe=1', 'venus_stage=21'} <= set(words)
            or len({w.partition('=')[0] for w in words}) != len(words)
            or (out / 'started.txt').exists() or not (out / 'kit-manifest.json').is_file()):
        return False
    data = (kit / 'manifest.json').read_bytes()
    if data != (out / 'kit-manifest.json').read_bytes():
        return False
    m = json.loads(data)
    if (m.get('camera_sensor') != 'main' or m.get('venus_probe') is not True or m.get('venus_stage') != 21
            or m.get('bootargs') != ' '.join(words) or m.get('storage_write') is not None
            or m.get('continuous_session') is not True or m.get('interactive_gpu') is not False):
        return False
    mode = m.get('stage'), m.get('camera_probe'), m.get('camera_app_scenario')
    manual = mode == ('native-ca', 'camera-live', 'manual')
    automatic = mode == ('camera-app', 'camera-app', 'video')
    if not (manual or automatic):
        return False
    if (m.get('physical_touch') is not manual or m.get('physical_buttons') is not manual
            or m.get('automatic_ui_input') is not automatic
            or not {f'buttons={int(manual)}', f'touchscreen={int(manual)}'} <= set(words)):
        return False
    loader = m['openduet']
    if (loader['storage'] != 'read-only' or loader['ram_load_only'] is not True or loader['control'] is not False
            or loader['sha256']['boot_image'] != VENUS_RX2):
        return False
    for name, expected in (('cepheus-ufs-loader.img', VENUS_RX2), ('flashboot.apfs', CAMERA_BOOTSTRAP),
                           ('gpt-install.bin', ufs_var.GPT_SHA256), ('ufs-install-proof.json', MI9_PROOF)):
        if m['files'][name]['sha256'] != expected or sha256((kit / name).read_bytes()).hexdigest() != expected:
            raise SystemExit('Unexpected Mi 9 Camera recovery input: ' + name)
    return True


def rx2_identity(tool, previous=None):
    """A fresh registry entry must appear at the same port after re-enumeration."""
    for _ in range(50):
        p = subprocess.run([tool], capture_output=True, text=True, timeout=3)
        value = p.stdout.strip()
        if p.returncode == 0:
            if not re.fullmatch(r'[0-9a-f]{1,16}:[0-9a-f]{8}', value):
                raise RuntimeError('Invalid RX2 registry identity')
            if previous is None:
                return value
            if value.split(':')[1] != previous.split(':')[1]:
                raise RuntimeError('RX2 changed USB port')
            if value != previous:
                return value
        elif p.returncode != 2 or previous is None:
            raise RuntimeError('Expected exactly one xnuloader USB device (18d1:d00d)')
        time.sleep(.2)
    raise RuntimeError('RX2 did not reappear after USB recovery')


def check_idle_rx2(fb):
    # IOKit can publish the device before its fastboot interface appears.
    for _ in range(15):
        devices = subprocess.check_output(['fastboot', 'devices'], text=True, timeout=5).split()
        if devices == ['xnuloader', 'fastboot']:
            break
        if devices:
            raise RuntimeError('Expected only the Mi 9 RX2')
        time.sleep(.2)
    else:
        raise RuntimeError('RX2 fastboot interface did not appear')
    for key, pattern in (('board', 'cepheus'), ('usb', r'rx2 .+'), ('result', 'idle')):
        reply = fb('getvar', key, timeout=5)
        values = [line for line in reply.splitlines() if line.startswith(key + ':')]
        if len(values) != 1 or not re.fullmatch(key + ': ' + pattern, values[0]):
            raise RuntimeError('Expected idle Mi 9 RX2, unexpected ' + key)


def stage_camera(fb, kit, out, recover):
    """Retry only failed stage writes. The caller owns the single oem run."""
    image = kit / 'flashboot.apfs'
    payload = out / 'run.xnup'
    if not recover:
        stage_camera_bootstrap(fb, image, out)
        fb('stage', str(payload))
        return
    gpt = (out / 'gpt-current.bin').read_bytes()
    if sha256(gpt).hexdigest() != ufs_var.GPT_SHA256 or gpt != (kit / 'gpt-install.bin').read_bytes():
        raise SystemExit('Unverified Mi 9 GPT before USB recovery')
    payload_hash = sha256(payload.read_bytes()).digest()
    with tempfile.TemporaryDirectory() as work:
        tool = pathlib.Path(work) / 'rx2-camera-usb'
        source = pathlib.Path(__file__).resolve().parent / 'nabu/rx2-camera-usb.c'
        subprocess.run(['/usr/bin/xcrun', 'clang', '-std=c11', '-O2', source, '-framework', 'IOKit',
                        '-framework', 'CoreFoundation', '-o', tool], check=True, timeout=30)
        identity = rx2_identity(tool)
        check_idle_rx2(fb)
        for attempt in range(MAX_CAMERA_RECOVERIES + 1):
            try:
                stage_camera_bootstrap(fb, image, out)
                if sha256(payload.read_bytes()).digest() != payload_hash:
                    raise SystemExit('Camera XNUP changed during staging')
                fb('stage', str(payload))
                return
            except CameraStageStall as error:
                if attempt == MAX_CAMERA_RECOVERIES or (out / 'started.txt').exists():
                    raise
                message = f'RX2 camera USB recovery {attempt + 1}/{MAX_CAMERA_RECOVERIES} id={identity}'
                print(message, flush=True)
                with (out / 'usb-recovery.log').open('a') as log:
                    print(message, error, file=log)
            # getvar may be wedged after a failed write. The helper verifies
            # the unique pre-stage registry entry again before reopening it.
            subprocess.run([tool, '--recover', identity], check=True, timeout=8)
            identity = rx2_identity(tool, identity)
            check_idle_rx2(fb)
            fresh = pathlib.Path(work) / f'gpt-{attempt}.bin'
            fb('oem', 'gpt', '0')
            fb('get_staged', str(fresh))
            if fresh.read_bytes() != gpt:
                raise SystemExit('GPT changed after Camera USB recovery')
            # The next stage_camera_bootstrap checks the actual resident CRC
            # before appending anything, even when only run.xnup failed.


def stage_camera_bootstrap(fb, image, out):
    """The pinned RX2 can append chunks. Resume only a verified in-RAM prefix."""
    data = image.read_bytes()
    if sha256(data).hexdigest() != CAMERA_BOOTSTRAP:
        raise SystemExit('Unknown RX2 camera bootstrap')
    if (out / 'started.txt').exists():
        raise SystemExit('Camera session already started')

    def resident():
        fb('oem', 'ramdisk', 'crc')
        fb('oem', 'log')
        crc = out / 'resident-crc.txt'
        crc.unlink(missing_ok=True)
        fb('get_staged', str(crc))
        log = crc.read_bytes().strip(b'\0')
        size = re.search(rb'ramdisk crc: (\d+) bytes', log)
        if not size or int(size[1]) > len(data):
            raise SystemExit('Unexpected RX2 bootstrap size')
        n = int(size[1])
        if n:
            value = re.search(rb'ramdisk crc 0: (?:0x)?([a-fA-F0-9]+)', log)
            if not value or int(value[1], 16) != zlib.crc32(data[:n]):
                raise SystemExit('RX2 bootstrap prefix mismatch')
        print('Mi 9 matched RAM bytes', n, 'of', len(data), flush=True)
        return n

    offset = resident()
    with tempfile.TemporaryDirectory() as work:
        part = pathlib.Path(work) / 'piece'
        while offset < len(data):
            chunk = data[offset:offset + 4 * 1024 * 1024]
            part.write_bytes(chunk)
            if offset:
                fb('oem', 'ramdisk', 'append')
            else:
                fb('oem', 'ramdisk', 'none')
                fb('oem', 'ramdisk')
            fb('stage', str(part))
            offset += len(chunk)
    if resident() != len(data):
        raise SystemExit('Incomplete RX2 camera bootstrap')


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
    if {'a640_dcvs=1', 'a640_dcvs=2', 'a640_sweep=5', 'a640_bw=1', 'a640_bench=1', 'a640_ui_only=1', 'a640_physical=1', 'a640_soak=180'}.intersection(words) and (args.seconds != 265 or args.write_var_store):
        parser.error('A640 DCVS requires a read-only boot with --seconds 265')
    if 'a640_interactive=1' in words:
        if (args.seconds or args.write_var_store or
                not {'a640_touch_boost=1', 'gpu_lease_renew=1', 'thermal=2', 'touchscreen=1',
                     'adreno_native=7', 'metal=1', 'osm_ui=1', 'buttons=1'} <= set(words)):
            parser.error('Touch DCVS requires renewable read-only Metal and --seconds 0')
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
            if command[0] == 'stage' and re.search(r'FAILED \(usb_write failed with status e00002ed\)\s*$', text, re.M):
                raise CameraStageStall(text)
            raise RuntimeError(text)
        with (out / 'transport.log').open('a') as f:
            f.write(text)
        return text

    recover = False
    product = fb('getvar', 'product')
    if 'product: cepheus' in product:
        if serial != proof['device_serial']:
            raise SystemExit('The installed UFS proof belongs to a different device.')
        if 'product: cepheus' in product.splitlines():
            recover = camera_recovery_profile(kit, out, args, serial, words)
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
    # The bootstrap lives in RAM. The system is read from darwin.
    if (not args.write_var_store and serial == 'xnuloader' and
            {'cam_sensor=main', 'cam_sensor=ultrawide', 'cam_rear=1'}.intersection(words) and
            {'cam=2', 'cam=4', 'cam=5'}.intersection(words)):
        stage_camera(fb, kit, out, recover)
    else:
        fb('oem', 'ramdisk', 'none')
        fb('oem', 'ramdisk')
        fb('stage', str(kit / 'flashboot.apfs'))
        fb('stage', str(out / 'run.xnup'))
    fb('oem', 'run')
    (out / 'started.txt').write_text(str(time.time()))
    print(f'UFS boot started; return timer {args.seconds}s. Evidence directory: {out}', flush=True)


if __name__ == '__main__':
    main()
