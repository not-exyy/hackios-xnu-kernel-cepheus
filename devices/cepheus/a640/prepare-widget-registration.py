#!/usr/bin/env python3
"""Verify and, if missing, request registration of one stock widget bundle in a read-only boot."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
WIDGET = runpy.run_path(str(HERE / 'prepare-widget-kit.py'))
TOOLS, ROOT, RECORD = (WIDGET[k] for k in ('TOOLS', 'ROOT', 'RECORD'))
SOURCE = HERE / 'widget-registration.m'
LIBRARY = '/lib/libhakios-widget-registration.dylib'
INSTALL = '/hakios' + LIBRARY


def stage(seed, out):
    if out.exists() or seed in out.parents:
        raise ValueError('Choose a new directory outside the seed')
    launcher, manifest = TOOLS['verify'](seed)
    if (launcher.get('persistent_data') is not False or manifest.get('storage_write') or
            not manifest.get('widget_test', {}).get('overlay') or
            not {'ufs_write=0', 'var_store_skip=db/hakios-image-id',
                 'exec_log=WidgetRenderer_Default'}.issubset(manifest['bootargs'].split())):
        raise ValueError('Expected the read-only widget candidate')
    entries = ROOT['read_root'](seed / 'root.apfs')
    conf = entries['/etc/inject.conf']
    if (LIBRARY in entries or INSTALL.encode() in conf.data or
            '/overlays/WidgetRenderer_Default.app/WidgetRenderer_Default' not in entries):
        raise ValueError('Expected the stock RAM widget bundle without a registration probe')
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        library = scratch / Path(LIBRARY).name
        env = os.environ.copy()
        env.setdefault('DEVELOPER_DIR', '/Applications/Xcode-beta.app/Contents/Developer')
        subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64', '-mios-version-min=16.5',
                        '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror', '-dynamiclib', '-install_name', INSTALL,
                        '-framework', 'Foundation', SOURCE, '-o', library], env=env, check=True)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', library], check=True)
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', library], check=True)
        entries[LIBRARY] = ROOT['Entry'](0o100755, 0, 0, library.read_bytes())
        entries['/etc/inject.conf'] = conf._replace(data=conf.data + (INSTALL + ' SpringBoard\n').encode())
        staged = scratch / 'kit'
        shutil.copytree(seed, staged)
        ROOT['write_root'](entries, scratch, staged / 'root.apfs')
        if ROOT['read_root'](staged / 'root.apfs') != entries:
            raise ValueError('Unexpected RAM root changes')
        manifest['files']['root.apfs'] = RECORD(staged / 'root.apfs')
        for path in (SOURCE, Path(__file__), library):
            rel = 'diagnostic-source/' + path.name
            shutil.copyfile(path, staged / rel)
            manifest['files'][rel] = RECORD(staged / rel)
        manifest['widget_registration'] = {'reference': launcher['manifest_sha256'], 'bundle': WIDGET['IDENTIFIER']}
        (staged / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        launcher.update(kit=str(out), manifest_sha256=RECORD(staged / 'manifest.json')['sha256'],
                        hardware_validation='Read-only registration probe. Inspect CEPHEUS_WIDGET lines.')
        (staged / 'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        TOOLS['verify'](staged)
        staged.rename(out)
    print(launcher['manifest_sha256'], out / 'launcher.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('seed', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    stage(args.seed.resolve(), args.output.resolve())
