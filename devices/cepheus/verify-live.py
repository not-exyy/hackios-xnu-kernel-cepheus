#!/usr/bin/env python3
"""Check one running Mi 9 through RX2. No reboot, writes or saved device logs."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def fastboot(*args):
    p = subprocess.run(['fastboot', *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors='replace', timeout=10, check=True)
    return p.stdout


def check_state():
    if fastboot('devices').split() != ['xnuloader', 'fastboot']:
        raise ValueError('Connect one running RX2 device.')
    for key, pattern in [('board', 'cepheus'), ('usb', r'rx2\b.*'), ('result', r'running\b.*')]:
        text = fastboot('-s', 'xnuloader', 'getvar', key)
        if not re.search(rf'^{key}: +{pattern}$', text, re.M):
            raise ValueError(f'Unexpected RX2 {key}.')


def summarize(log):
    if re.search(r'^(?:panic\(|panic:|Kernel panic)', log, re.M):
        raise ValueError('Kernel panic in the live log.')
    checks = [
        ('Mi 9 / SM8150', r'^board: cepheus \(Xiaomi Mi 9, sm8150\)'),
        ('Resident XNU', r'^resident: flashboot and XNUP SHA-256 verified, starting XNU'),
        ('UFS restore', r'^var_store: .+ files .+ back in /private/var'),
        ('FTM5 scan', r'^ftm5: .*active scan'),
        ('Adreno fence', r'^adreno-native: user fence=([1-9]\d*) observed=\1 .* fault=0\b'),
        ('SpringBoard surface', r'^MiniIOSurface: SpringBoard\[\d+\] created surface '),
        ('Media service', r'^camera-store: waiting for stop'),
    ]
    return [(label, bool(re.search(pattern, log, re.M))) for label, pattern in checks]


def main():
    check_state()
    with tempfile.TemporaryDirectory(prefix='cepheus-') as directory:
        subprocess.run([sys.executable, Path(__file__).with_name('capture-live.py'), directory, '--log-only'],
                       timeout=60, capture_output=True, check=True)
        log = (Path(directory) / 'kernel.log').read_text(errors='replace')
    check_state()
    results = summarize(log)
    for label, seen in results:
        print(f'{label}: {"OK" if seen else "not observed"}')
    if not all(ok for _, ok in results):
        raise ValueError('Incomplete boot evidence. Early log entries may have expired.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, subprocess.SubprocessError):
        sys.exit('Live capture failed. Check fastboot, USB and RX2.')
    except ValueError as exc:
        sys.exit(str(exc))
