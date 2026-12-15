"""Return the attached cepheus from RX2 through the normal reboot path to stock Fastboot."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('log', type=Path)
parser.add_argument('--end-session', action='store_true')
parser.add_argument('--serial', default=os.environ.get('FASTBOOT_SERIAL'), help='stock Android/Fastboot serial')
args = parser.parse_args()
if not args.serial:
    parser.error('Pass --serial or set FASTBOOT_SERIAL.')
serial = args.serial
log = args.log.open('x')

def call(*cmd):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=8)
    output = p.stdout + p.stderr
    log.write(' '.join(cmd) + '\n' + output + '\n')
    log.flush()
    p.check_returncode()
    if re.search(r'\bFAILED \(', output):
        raise RuntimeError(output.strip())
    return output

def rx(*args):
    return call('fastboot','-s','xnuloader',*args)

devices = call('fastboot','devices').split()
if devices == ['xnuloader','fastboot']:
    if 'board: cepheus' not in rx('getvar','board') or 'usb: rx2 ' not in rx('getvar','usb'):
        raise SystemExit('Expected cepheus RX2')
    def state():
        match = re.search(r'^result: (\S+)', rx('getvar', 'result'), re.M)
        if match is None:
            raise SystemExit('RX2 did not report its state.')
        return match[1]

    current = state()
    if current == 'running':
        if not args.end_session:
            raise SystemExit('Use --end-session to stop the current RAM session.')
        rx('oem', 'stop')
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            if 'xnuloader' not in call('fastboot', 'devices').split():
                current = None  # The native shutdown already reset the device.
                break
            try:
                current = state()
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                continue
            if current in ('idle', 'returned'):
                break
            time.sleep(1)
        else:
            raise SystemExit('RX2 did not finish its shutdown. Leaving the session alone.')
    if current in ('idle', 'returned'):
        rx('reboot')
    elif current is not None:
        raise SystemExit('Loader is busy.')
elif devices and devices != [serial,'fastboot']:
    raise SystemExit('Unrecognized Fastboot device')
sent = False
for _ in range(120):
    devices = subprocess.check_output(['fastboot','devices'],text=True).split()
    if devices == [serial,'fastboot']:
        if 'product: cepheus' not in call('fastboot','-s',serial,'getvar','product'):
            raise SystemExit('Unexpected stock Fastboot product')
        break
    if not sent and [serial,'device'] in [l.split() for l in subprocess.check_output(['adb','devices'],text=True).splitlines()]:
        if call('adb','-s',serial,'shell','getprop','ro.product.device').strip() != 'cepheus':
            raise SystemExit('Unexpected Android product')
        call('adb','-s',serial,'reboot','bootloader')
        sent = True
    time.sleep(1)
else:
    raise SystemExit('Phone has not reached stock Fastboot')
