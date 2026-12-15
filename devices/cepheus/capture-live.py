#!/usr/bin/env python3
"""Save the live loader's screen first, then its log, without stopping XNU."""
import argparse
import datetime
import fcntl
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time
import zlib


def png_from_frame(raw, geometry):
    match = re.search(r'screen:\s*(\d+)\s+(\d+)\s+(\d+)', geometry)
    if not match:
        raise ValueError('Loader did not return screen geometry')
    width, height, stride = map(int, match.groups())
    if not (0 < width <= 8192 and 0 < height <= 8192 and width * 4 <= stride <= 65536):
        raise ValueError('Invalid framebuffer geometry')
    if len(raw) != stride * height:
        raise ValueError(f'Truncated framebuffer: {len(raw)} bytes, expected {stride * height}')
    rows = bytearray()
    for y in range(height):
        line = raw[y * stride:y * stride + width * 4]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = line[2::4], line[1::4], line[0::4]
        rows.append(0)
        rows.extend(rgb)

    def chunk(kind, body):
        return (struct.pack('>I', len(body)) + kind + body +
                struct.pack('>I', zlib.crc32(kind + body)))

    return (b'\x89PNG\r\n\x1a\n' +
            chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='new evidence directory')
    parser.add_argument('--serial', default='xnuloader')
    parser.add_argument('--screen-only', action='store_true')
    parser.add_argument('--log-only', action='store_true')
    args = parser.parse_args()
    if args.screen_only and args.log_only:
        parser.error('Choose only one export filter')
    args.output.mkdir(parents=True, exist_ok=True)
    if any(args.output.iterdir()):
        parser.error('Choose an empty output directory to preserve earlier evidence')
    report = {'started_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
              'serial': args.serial, 'commands': [], 'artifacts': {}, 'errors': {}}

    def save_report():
        (args.output / 'capture.json').write_text(json.dumps(report, indent=2) + '\n')

    def artifact(name):
        data = (args.output / name).read_bytes()
        report['artifacts'][name] = {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}

    def fastboot(*command, timeout=12):
        command = list(map(str, command))
        before = time.monotonic()
        entry = {'command': command}
        report['commands'].append(entry)
        try:
            result = subprocess.run(['fastboot', '-s', args.serial, *command],
                                    capture_output=True, timeout=timeout)
            entry['returncode'] = result.returncode
            entry['response'] = (result.stdout + result.stderr).decode(errors='replace')
            if result.returncode:
                raise RuntimeError(entry['response'].strip())
            return entry['response']
        except subprocess.TimeoutExpired as exc:
            entry['timeout'] = True
            entry['response'] = ((exc.stdout or b'') + (exc.stderr or b'')).decode(errors='replace')
            raise RuntimeError(f'USB command timed out: {command[0]}') from exc
        finally:
            entry['elapsed_seconds'] = round(time.monotonic() - before, 3)
            save_report()

    lockname = hashlib.sha256(args.serial.encode()).hexdigest()[:16]
    with (Path(tempfile.gettempdir()) / f'hakios-capture-{lockname}.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.error('Another capture owns this loader connection')
        try:
            product = fastboot('getvar', 'product')
            if not re.search(r'product:\s*xnuloader\b', product):
                raise RuntimeError('Expected the live xnuloader; no export commands sent')
        except RuntimeError as exc:
            report['errors']['transport'] = str(exc)
            save_report()
            print(str(exc), flush=True)
            return 1
        if not args.log_only:
            try:
                fastboot('oem', 'screenshot')
                geometry = fastboot('getvar', 'screen')
                (args.output / 'geometry.txt').write_text(geometry)
                fastboot('get_staged', args.output / 'screen.raw', timeout=40)
                (args.output / 'screen.png').write_bytes(
                    png_from_frame((args.output / 'screen.raw').read_bytes(), geometry))
                for name in ('screen.raw', 'screen.png', 'geometry.txt'):
                    artifact(name)
                print(args.output / 'screen.png', flush=True)
            except (RuntimeError, ValueError, OSError) as exc:
                report['errors']['screen'] = str(exc)
        if not args.screen_only:
            try:
                fastboot('oem', 'log')
                fastboot('get_staged', args.output / 'kernel.raw', timeout=30)
                data = (args.output / 'kernel.raw').read_bytes()
                if not data:
                    raise ValueError('Loader returned an empty log')
                (args.output / 'kernel.log').write_text(data.replace(b'\0', b'').decode(errors='replace'))
                artifact('kernel.raw')
                artifact('kernel.log')
                print(args.output / 'kernel.log', flush=True)
            except (RuntimeError, ValueError, OSError) as exc:
                report['errors']['log'] = str(exc)
        try:
            (args.output / 'result.txt').write_text(fastboot('getvar', 'result'))
            artifact('result.txt')
        except RuntimeError as exc:
            report['errors']['result'] = str(exc)
        report['finished_utc'] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        save_report()
        for kind, error in report['errors'].items():
            print(f'{kind}: {error}', flush=True)
        return int(bool(report['errors']))


if __name__ == '__main__':
    raise SystemExit(main())
