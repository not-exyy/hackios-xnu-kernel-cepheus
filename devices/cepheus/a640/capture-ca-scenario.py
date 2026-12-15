#!/usr/bin/env python3
"""Capture scheduled UI evidence from an already booted CA RAM diagnostic."""
import argparse
from pathlib import Path
import subprocess
import sys
import time

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('evidence', type=Path)
p.add_argument('--kit', type=Path, required=True)
p.add_argument('--interactive', action='store_true', help='capture physical-input session without labeling frames as scripted UI actions')
p.add_argument('--write-var-store', action='store_true', help='capture before the write-enabled profile starts saving on return')
a = p.parse_args()
here = Path(__file__).resolve().parent
start_file = a.evidence / 'started.txt'
deadline = time.monotonic() + 120
while not start_file.exists():
    if time.monotonic() >= deadline:
        raise SystemExit('RAM boot did not start')
    time.sleep(.5)
start = float(start_file.read_text())
# run.py owns the early capture. Synthetic actions are in ca-scenario.rc.
frames = [(140, 'home-first'), (155, 'page'), (170, 'home-return'), (195, 'settings'), (210, 'scroll')]
if a.write_var_store:
    frames.extend([(240, 'scroll-return'), (250, 'complete')])
else:
    frames.extend([(240, 'scroll-return'), (260, 'home'), (290, 'complete')])
for target, name in frames:
    if a.interactive and name != 'complete':
        name = f'frame{target}'
    while target - (time.time() - start) > 0:
        time.sleep(min(30, target - (time.time() - start)))
    print(f'{name}: elapsed {time.time() - start:.1f}s', flush=True)
    subprocess.run([sys.executable, here.parent / 'capture-live.py', str(a.evidence / name)], check=True)
result = subprocess.run([sys.executable, here / 'result.py', str(a.evidence), '--kit', str(a.kit)], check=False)
raise SystemExit(result.returncode)
