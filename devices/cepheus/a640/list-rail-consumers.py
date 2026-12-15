#!/usr/bin/env python3
"""List explicit CX/MX supply phandles in the pinned physical cepheus DTB."""
import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('dtb', type=Path)
args = parser.parse_args()
digest = hashlib.sha256(args.dtb.read_bytes()).hexdigest()
if digest != 'e763ea42a69c53c21d0bb720dbe8372d7647bf585b9064e1320739b86fb2ba9c':
    parser.error('expected the merged DTB recovered from this phone')

# dtc normalizes node openings, endings and scalar phandles to single lines.
tree = subprocess.check_output(['dtc', '-q', '-I', 'dtb', '-O', 'dts', args.dtb], text=True)
nodes, stack = {}, []
for line in map(str.strip, tree.splitlines()):
    if line.endswith(' {'):
        name = line[:-2].split()[-1]
        stack.append('' if name == '/' else name)
        nodes['/'.join(stack) or '/'] = {}
    elif line == '};':
        stack.pop()
    elif stack and line.endswith(';'):
        key, _, value = line[:-1].partition(' = ')
        nodes['/'.join(stack) or '/'][key] = value
if stack:
    raise ValueError('incomplete dtc output')

providers = {}
for path, props in nodes.items():
    parent = path.rsplit('/', 1)[0]
    if parent not in ('/soc/rpmh-regulator-cxlvl', '/soc/rpmh-regulator-mxlvl') or 'regulator-name' not in props:
        continue
    handle = props['phandle']
    providers[handle] = dict(path=path, name=props['regulator-name'].strip('"'),
                             sets=int(props['qcom,set'][1:-1], 0), consumers=[])
for path, props in nodes.items():
    for name, value in props.items():
        if name.endswith('-supply') and value in providers:
            providers[value]['consumers'].append(dict(path=path, property=name))
if len(providers) != 6 or not all(re.fullmatch(r'<0x[0-9a-f]+>', key) for key in providers):
    raise ValueError('unexpected provider inventory')
print(json.dumps(dict(dtb_sha256=digest, regulators=providers), indent=2))
