"""Run a verified cepheus A640 diagnostic kit on UFS, saving the inputs and live USB evidence."""
import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from hashlib import sha256
from pathlib import Path

here = Path(__file__).resolve().parent.parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('kit', type=Path)
parser.add_argument('out', type=Path)
parser.add_argument('--return-current', action='store_true', help='end the currently running RAM session before boot')
parser.add_argument('--write-var-store', action='store_true', help='use the archive-only writable UFS profile')
parser.add_argument('--continuous', action='store_true', help='use the renewable Metal session with manual stop')
parser.add_argument('--capture-after', type=int, default=30)
args = parser.parse_args()
if not 10 <= args.capture_after <= 300:
    parser.error('capture delay must be between 10 and 300 seconds')
kit, out = args.kit.resolve(), args.out.resolve()
manifest = json.loads((kit/'manifest.json').read_text())
if args.continuous and (manifest['stage'] != 'native-ca' or manifest.get('continuous_session') is not True or
                        'gpu_lease_renew=1' not in manifest['bootargs'].split()):
    parser.error('Continuous Metal requires a renewable-session kit')
if args.write_var_store and (manifest['stage'] != 'native-ca' or args.return_current):
    parser.error('Write-enabled runs require a native-ca kit and an already ended session')
for name, row in manifest['files'].items():
    if sha256((kit/name).read_bytes()).hexdigest() != row['sha256']:
        sys.exit(f'Kit hash mismatch: {name}')
for name, row in manifest.get('native_sources', {}).items():
    if sha256((kit/name).read_bytes()).hexdigest() != row['sha256']:
        sys.exit(f'Native source hash mismatch: {name}')
if out.exists():
    sys.exit(f'Choose a new evidence directory: {out}')
out.mkdir(parents=True)
shutil.copy2(kit/'manifest.json', out/'kit-manifest.json')
def fb(*cmd):
    p = subprocess.run(['fastboot','-s','xnuloader',*cmd],capture_output=True,timeout=6)
    result = (p.stdout+p.stderr).decode(errors='replace')
    with (out/'loader.log').open('a') as f:
        f.write(f'fastboot {" ".join(cmd)}\n{result}')
    p.check_returncode()
    return result
def result():
    match = re.search(r'\bresult:\s*(\w+)', fb('getvar','result'))
    if not match:
        raise RuntimeError('Loader returned no result')
    return match[1]
# Both EFI providers expose the same board and USB names. Boot the exact
# image from stock Fastboot for diagnostics that depend on U-Boot.
if manifest['stage'] in ('cx-trial', 'gmu-clocks', 'gmu-parent', 'arc-mol', 'ddr-smem', 'ddr-smem-v11', 'rsc-history', 'rsc-uboot', 'drv2-consumers'):
    if manifest['files']['cepheus-ufs-loader.img']['sha256'] != 'acf30b8988c36aec09bba03af72d5714f893aa33139333326efd34105462a36e':
        sys.exit('Unexpected read-only U-Boot image')
    reset = [sys.executable, here/'a640/to-stock-fastboot.py', out/'to-stock.log']
    if args.return_current:
        reset.append('--end-session')
    subprocess.run(reset, check=True)
if manifest['stage'] in ('native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca', 'ca-software'):
    reset = [sys.executable, here/'a640/to-stock-fastboot.py', out/'to-stock.log']
    if args.return_current:
        reset.append('--end-session')
    subprocess.run(reset, check=True)
# boot-ufs also checks the device serial when loading from stock Fastboot.
devices = subprocess.check_output(['fastboot','devices'],text=True).splitlines()
if len(devices) != 1:
    sys.exit('Connect one cepheus')
if devices[0].split()[0] == 'xnuloader':
    if 'board: cepheus' not in fb('getvar','board') or 'usb: rx2 ' not in fb('getvar','usb'):
        sys.exit('Expected cepheus with rx2')
    if result() == 'running':
        if not args.return_current:
            sys.exit('Current XNU is running. Use --return-current to end its RAM session.')
        fb('oem','stop')
        deadline = time.monotonic()+30
        while result() == 'running' and time.monotonic() < deadline:
            time.sleep(.5)
    if result() not in ('idle','returned'):
        sys.exit('Loader is not ready')
seconds = '0' if args.continuous else '265' if args.write_var_store else '420' if manifest['stage'] in ('native-ca', 'ca-software') else '180'
boot = [sys.executable, here/'boot-ufs.py', kit, '--seconds', seconds, '--out', out]
if args.write_var_store:
    boot.append('--write-var-store')
subprocess.run(boot, check=True)
fb('getvar','usb')
remaining = args.capture_after
while remaining:
    step = min(remaining, 30)
    time.sleep(step)
    remaining -= step
capture = subprocess.run([sys.executable,here/'capture-live.py',out/'live'])
summary = subprocess.run([sys.executable,here/'a640/result.py',out,'--kit',kit])
if not summary.returncode:
    diagnostic = json.loads((out/'result.json').read_text())['diagnostic']
    if manifest['stage'] in ('native-ca', 'ca-software'):
        print(diagnostic['verdict'], 'GPU-linked swaps:', len(diagnostic.get('gpu_linked_swaps', [])))
    else:
        print('\n'.join(diagnostic['lines']))
sys.exit(capture.returncode or summary.returncode)
