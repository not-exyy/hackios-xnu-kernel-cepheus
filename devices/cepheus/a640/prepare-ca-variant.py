#!/usr/bin/env python3
"""Prepare a single-argument CA A/B kit while preserving kernel, RAM root and loader bytes."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import shutil

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('seed', type=Path)
p.add_argument('destination', type=Path)
p.add_argument('--noubwc', action='store_true', required=True)
a = p.parse_args()
m = json.loads((a.seed/'manifest.json').read_text())
if m['stage'] != 'native-ca':
    p.error('Expected a verified native-ca seed')
for section in ('files', 'native_sources'):
    for name, row in m.get(section, {}).items():
        data = (a.seed/name).read_bytes()
        if len(data) != row['bytes'] or sha256(data).hexdigest() != row['sha256']:
            raise SystemExit('Seed mismatch: ' + name)
words = m['bootargs'].split()
if any(w.startswith('metal_noubwc=') for w in words):
    p.error('Seed already specifies metal_noubwc')
shutil.copytree(a.seed, a.destination)
words.append('metal_noubwc=1')
args = ' '.join(words)
(a.destination/'bootargs.txt').write_text(args+'\n')
m['bootargs'] = args
data = (a.destination/'bootargs.txt').read_bytes()
m['files']['bootargs.txt'] = dict(bytes=len(data), sha256=sha256(data).hexdigest())
m['ca_variant'] = dict(argument='metal_noubwc=1', seed_manifest_sha256=sha256((a.seed/'manifest.json').read_bytes()).hexdigest(), root_kernel_loader_unchanged=True)
(a.destination/'manifest.json').write_text(json.dumps(m, indent=2)+'\n')
