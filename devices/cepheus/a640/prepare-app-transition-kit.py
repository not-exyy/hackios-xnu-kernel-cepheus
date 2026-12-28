#!/usr/bin/env python3
"""Install the 24B156 SpringBoard app transition contour fix in a verified RAM kit."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]
REPO = TOP
SOURCES = REPO / 'userland/userland/src'
TOOLS = runpy.run_path(str(HERE / 'prepare-audio-lock.py'))
VERIFY, RECORD, ROOT = TOOLS['verify'], TOOLS['RECORD'], TOOLS['ROOT']
LIBRARY = '/lib/libhakios-sb.dylib'
LAUNCHD = b'exec /sbin/launchd.darwin\n'


def build(scratch):
    obj = scratch / 'obj'
    log = scratch / 'springboard-build.log'
    signer = scratch / 'sign-library.sh'
    signer.write_text('#!/bin/sh\nset -eu\n[ "$#" = 2 ] && [ "$1" = -S ] || exit 2\n'
                      'exec /usr/bin/codesign --force --sign - --timestamp=none "$2"\n')
    signer.chmod(0o755)
    env = dict(os.environ, IOS=str(TOP/'firmware/ios27-24B156'), OBJ=str(obj), BUILD='24B156',
               PRODUCT='iPhone12,1', BOARD='cepheus', DARWIN_LD='/usr/bin/ld', LDID=str(signer))
    env.setdefault('DEVELOPER_DIR', '/Applications/Xcode-beta.app/Contents/Developer')
    env.setdefault('DARWIN_SDK', str(TOP/'firmware/tools/theos-sdks/iPhoneOS16.5.sdk'))
    with log.open('wb') as output:
        result = subprocess.run(['bash', 'darwin/userland/inj26.sh'], cwd=REPO, env=env,
                                stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        raise ValueError(f'SpringBoard build failed\n{log.read_text()[-4000:]}')
    library = obj / Path(LIBRARY).name
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', library], check=True)
    return library, log


def stage(seed, out, scenario):
    launcher, manifest = VERIFY(seed)
    if out.exists() or seed in out.parents:
        raise ValueError('Choose a new directory outside the seed')
    words = manifest['bootargs'].split()
    if (manifest['stage'] != 'native-ca' or 'metal=1' not in words or not launcher.get('interactive')
            or 'root_apfs=ufs_darwin' not in words or 'touchscreen=1' not in words):
        raise ValueError('Expected the verified interactive Metal kit')
    if scenario and launcher.get('persistent_data'):
        raise ValueError('Use the read-only kit for scripted input')
    entries = ROOT['read_root'](seed / 'root.apfs')
    if b'/hakios/lib/libhakios-sb.dylib SpringBoard' not in entries['/etc/inject.conf'].data.splitlines():
        raise ValueError('Expected an existing SpringBoard injection entry')

    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        library, log = build(scratch)
        original = entries[LIBRARY]
        entries[LIBRARY] = original._replace(data=library.read_bytes())
        changed = [LIBRARY]
        if scenario:
            rc = entries['/etc/rc']
            if not rc.data.endswith(LAUNCHD):
                raise ValueError('Unexpected RAM startup script')
            action = scenario.read_bytes().strip() + b'\n'
            entries['/etc/rc'] = rc._replace(data=rc.data.removesuffix(LAUNCHD) + action + LAUNCHD)
            changed.append('/etc/rc')

        staged = scratch / 'kit'
        shutil.copytree(seed, staged)
        ROOT['write_root'](entries, scratch, staged / 'root.apfs')
        if ROOT['read_root'](staged / 'root.apfs') != entries:
            raise ValueError('RAM root readback differs from the intended contents')
        manifest['files']['root.apfs'] = RECORD(staged / 'root.apfs')
        snapshots = [library, log, SOURCES/'inject_sb.c', SOURCES/'cepheus_app_close_shape.h',
                     REPO/'workbench/cepheus_app_close_shape_test.c', Path(__file__)]
        if scenario:
            snapshots.append(scenario)
        for path in snapshots:
            name = 'diagnostic-source/app-transition/' + path.name
            (staged / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, staged / name)
            manifest['native_sources'][name] = RECORD(staged / name)
        manifest['app_transition_shape'] = {'seed_manifest_sha256': launcher['manifest_sha256'],
                                            'changed_ram_paths': changed, 'library': RECORD(library),
                                            'build': '24B156', 'product': 'iPhone12,1'}
        (staged / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        launcher = {name: value for name, value in launcher.items() if not name.startswith('verified_')}
        launcher.update(kit=str(out.relative_to(TOP) if out.is_relative_to(TOP) else out),
                        manifest_sha256=RECORD(staged / 'manifest.json')['sha256'],
                        hardware_validation='App opening and closing contour candidate for Mi 9 24B156.')
        (staged / 'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        VERIFY(staged)
        staged.rename(out)
    print(launcher['manifest_sha256'], out / 'launcher.json')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('seed', type=Path)
    cli.add_argument('output', type=Path)
    cli.add_argument('--scenario', type=Path, help='optional input scenario for a read-only test kit')
    args = cli.parse_args()
    try:
        stage(args.seed.resolve(), args.output.resolve(), args.scenario)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        cli.error(str(error))
