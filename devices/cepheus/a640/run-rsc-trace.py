#!/usr/bin/env python3
"""Capture RO U-Boot's DRV2 telemetry before and after a read-only 24B156 boot."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import time

from restore import CEPHEUS, MANIFEST_SHA256, UFS_ROOT, digest, fastboot, getvar, ready, snapshot


def decode(path):
    raw = path.read_bytes()
    magic, size, probes, sends, triggers = struct.unpack_from('<5I', raw)
    if magic != 0x32534352 or len(raw) != size or size not in (196, 212) or triggers > sends:
        raise ValueError('Invalid DRV2 trace')
    points = {}
    for index, label in enumerate(('board_init', 'pre_probe', 'pre_send', 'efi_usb_register')):
        state, rid, shape, *values = struct.unpack_from('<11I', raw, 20 + 44 * index)
        if state not in (0, 1, 2) or (state == 0 and any((rid, shape, *values))):
            raise ValueError(f'Invalid sample at {label}')
        points[label] = None
        if state:
            points[label] = dict(id=f'{rid:#010x}', geometry=f'{shape:#010x}', valid=state == 1)
        if state == 1:
            points[label].update(status=values[0:2], enable=values[2:4],
                                 end_status=values[4:6], end_enable=values[6:8],
                                 stable_idle=(values[:4] == values[4:] and values[:2] == [1, 1]))
    if (not probes and points['pre_probe']) or (not sends and points['pre_send']):
        raise ValueError('DRV2 counters and samples disagree')
    trace = dict(probe_calls=probes, send_calls=sends, trigger_calls=triggers, points=points,
                 raw_sha256=digest(path))
    if size == 212:
        calls, expected, address, result = struct.unpack_from('<IIIi', raw, 196)
        trace['intercepted_read'] = dict(calls=calls, expected_addr=expected, address=address, result=result)
    return trace


def export(out, phase):
    serial = 'xnuloader'
    trace = out / f'{phase}-trace.bin'
    z = out / f'{phase}-darwin.bin'

    fastboot(out, serial, 'oem', 'darwin-read', '0', '0', '1000')
    fastboot(out, serial, 'get_staged', z)
    if z.stat().st_size != 4096 or z.read_bytes()[32:36] != b'NXSB':
        raise ValueError('Expected the Darwin APFS container superblock')
    fastboot(out, serial, 'oem', 'rsc-trace')
    fastboot(out, serial, 'get_staged', trace)
    data = decode(trace)
    data['darwin_sha256'] = digest(z)
    (out / f'{phase}.json').write_text(json.dumps(data, indent=2) + '\n')
    print(f'{phase}: {data}', flush=True)
    return data


def until_returned(out):
    first = getvar(out, 'xnuloader', 'result')
    if first.startswith('running '):
        fastboot(out, 'xnuloader', 'oem', 'stop')
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        state = getvar(out, 'xnuloader', 'result')
        if state.startswith('returned '):
            return
        if not state.startswith('running '):
            raise ValueError(f'Unexpected state {state}')
        time.sleep(0.5)
    raise TimeoutError('24B156 did not return to RX2')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('sha256')
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    if digest(args.image) != args.sha256:
        parser.error('Trace loader SHA-256 differs')
    out = args.out.resolve()
    out.mkdir()
    kit, proof = snapshot(out)
    loader = kit / 'cepheus-ufs-loader.img'
    loader.write_bytes(args.image.read_bytes())
    manifest_path = kit / 'manifest.json'
    source_manifest = manifest_path.rename(kit / 'source-manifest.json')
    manifest = json.loads(source_manifest.read_text())
    manifest['files'][loader.name] = dict(sha256=args.sha256, bytes=loader.stat().st_size)
    manifest['source_manifest_sha256'] = MANIFEST_SHA256
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
    report = dict(loader_sha256=args.sha256, source_manifest_sha256=MANIFEST_SHA256,
                  kit_manifest_sha256=digest(manifest_path),
                  kernel_sha256=digest(kit / 'kernel.macho'), root_sha256=digest(kit / 'root.apfs'),
                  system_sha256_from_install_readback=proof['readback_sha256'], fence=None, readback=None)
    try:
        subprocess.run([sys.executable, CEPHEUS / 'a640/to-stock-fastboot.py', out / 'to-stock.log',
                        '--end-session'], check=True)
        ready(out, kit, proof, False)
        report['before_xnu'] = export(out, 'before')
        subprocess.run([sys.executable, kit / 'boot-ufs.py', kit, '--serial', 'xnuloader',
                        '--seconds', '150', '--out', out], check=True)
        time.sleep(50)
        subprocess.run([sys.executable, CEPHEUS / 'capture-live.py', out / 'live'], check=True)
        log = (out / 'live/kernel.log').read_text()
        observed = [line.removeprefix('cmdline: ') for line in log.splitlines() if line.startswith('cmdline: ')]
        args_sent = (out / 'bootargs.txt').read_text().strip()
        if (len(observed) != 1 or not observed[0].endswith(' ' + args_sent) or UFS_ROOT not in log or
                not (out / 'live/result.txt').read_text().startswith('result: running ')):
            raise ValueError('24B156 capture did not confirm the expected read-only UFS boot')
        report['kernel_cmdline'] = observed[0]
        report['gpt_current_equals_install'] = digest(out / 'gpt-current.bin') == digest(kit / 'gpt-install.bin')
        report['live_capture'] = json.loads((out / 'live/capture.json').read_text())['artifacts']
        until_returned(out)
        report['after_xnu'] = export(out, 'after')
        if report['before_xnu']['darwin_sha256'] != report['after_xnu']['darwin_sha256']:
            raise ValueError('Darwin superblock changed across the read-only run')
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as error:
        report['error'] = str(error)
        raise
    finally:
        (out / 'result.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
