#!/usr/bin/env python3
"""Stage the missing 24B156 Home widget renderer in a separate RAM kit."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]
REPO = TOP
TOOLS = runpy.run_path(str(HERE / 'prepare-audio-lock.py'))
ROOT, RECORD = TOOLS['ROOT'], TOOLS['RECORD']
CHECK = runpy.run_path(str(HERE / 'metal-air-manifest.py'))['check_pages']
SERVICE = 'WidgetRenderer_Default'
BUNDLE = SERVICE + '.app'
IDENTIFIER = 'com.apple.chrono.WidgetRenderer-Default'
SOURCE = TOP / 'firmware/ios27-24B156/rootfs/Applications' / BUNDLE
SOURCE_SHA = '5219e107e167934729ffc8fafac7b14a81bcd924959390835d1174632471d142'
SYSTEM_SHA = '17e925ae6ff9abac9cfc7cf4e3f03da97aa02a30290a7400677caf4bbb9714a6'
HELPER = '/bin/cepheus-ca-resources'


def verify_source():
    digest = sha256()
    for path in sorted(SOURCE.rglob('*')):
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise ValueError(f'Unexpected file type at {path}')
        digest.update(str(path.relative_to(SOURCE)).encode() + b'\x00')
        digest.update(sha256(path.read_bytes()).digest() if path.is_file() else b'/')
    info = plistlib.loads((SOURCE / 'Info.plist').read_bytes())
    if (digest.hexdigest() != SOURCE_SHA or info['CFBundleExecutable'] != SERVICE or
            info['CFBundleIdentifier'] != IDENTIFIER or 'hidden' not in info['SBAppTags']):
        raise ValueError('Expected the hidden 24B156 widget renderer from the local IPSW')


def install(entries):
    verify_source()
    src = SOURCE / SERVICE
    original = RECORD(src)
    pages = CHECK(src)
    files = {}
    for path in [SOURCE, *sorted(SOURCE.rglob('*'))]:
        rel = str(path.relative_to(SOURCE.parent))
        target = '/overlays/' + rel
        if target in entries:
            raise ValueError(f'Existing RAM path {target}')
        if path.is_dir():
            entries[target] = ROOT['Entry'](0o40755, 0, 0, None)
            continue
        data = path.read_bytes()
        entries[target] = ROOT['Entry'](0o100755 if path == src else 0o100644, 0, 0, data)
        files[rel] = {'bytes': len(data), 'sha256': sha256(data).hexdigest()}
    verify_source()
    if files[f'{BUNDLE}/{SERVICE}'] != original:
        raise ValueError('Staged executable differs from the original IPSW')
    return {'origin': str(SOURCE.relative_to(TOP)), 'bundle_id': IDENTIFIER,
            'source_tree_sha256': SOURCE_SHA, 'original_executable': original,
            'original_pages': pages, 'files': files}


def install_identity(entries, scratch, inventory):
    digest = sha256(json.dumps(inventory['files'], sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    build = scratch / 'store'
    with (scratch / 'widget-store.log').open('wb') as log:
        subprocess.run(['bash', HERE / 'build-widget-store.sh', build, digest],
                       check=True, stdout=log, stderr=subprocess.STDOUT)
    original = entries['/bin/var_store']
    if original.data != (build / 'baseline').read_bytes():
        raise ValueError('The unmodified archive tool must reproduce the verified seed binary')
    binary = (build / 'var_store').read_bytes()
    if b'+' + digest.encode() + b'\0' not in binary:
        raise ValueError('Missing LaunchServices overlay digest')
    entries['/bin/var_store'] = original._replace(data=binary)
    inventory['launchservices_overlay_id'] = digest
    inventory['archive_tool'] = {name: RECORD(build / name) for name in ('baseline', 'var_store')}


def stage(seed, out, control=False, live=False):
    if out.exists() or seed in out.parents:
        raise ValueError('Choose a new directory outside the seed')
    launcher, manifest = TOOLS['verify'](seed)
    args = manifest['bootargs'].split()
    required = {f'ufs_write={int(live)}', 'var_store=1', 'root_apfs=ufs_darwin', 'metal=1'}
    if live:
        required.update(('ufs_var_native=0', 'var_save_ms=200000', 'keep_words=var_store'))
    if (manifest['stage'] != 'native-ca' or launcher.get('persistent_data') is not live or
            manifest.get('storage_write') != ({'first': 8 << 30, 'end': 12 << 30} if live else None) or
            manifest['system_sha256_from_ufs_install_proof'] != SYSTEM_SHA or not required.issubset(args) or
            any(x.startswith(('exec_log=', 'var_store_skip=')) for x in args)):
        raise ValueError('Seed storage policy or 24B156 Metal profile mismatch')
    entries = ROOT['read_root'](seed / 'root.apfs')
    if (entries[HELPER].data != (seed / 'ca-resources').read_bytes() or
            not entries['/etc/rc'].data.startswith(b'/hakios/bin/cepheus-ca-resources --audio-hal --ringtones\n') or
            b'var_store_skip=' not in entries['/bin/var_store'].data):
        raise ValueError('Missing pre-launchd resources or archive filtering')
    # The saved database predates this app. Omit only the image marker on restore
    # so launchservices_settle lets lsd reindex in RAM. The archive stays intact.
    if live:
        if (control or b'rwtouch' in entries['/etc/rc'].data or
                entries['/etc/rc'].data.splitlines().count(b'/hakios/bin/var_store watch 180 &') != 1):
            raise ValueError('Expected an interactive RAM kit with the archive watcher')
    else:
        args.extend(('var_store_skip=db/hakios-image-id', 'exec_log=' + SERVICE))
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        staged = scratch / 'kit'
        shutil.copytree(seed, staged)
        if not control:
            inventory = install(entries)
            extra = []
            if live:
                install_identity(entries, scratch, inventory)
                extra = [HERE / 'build-widget-store.sh', scratch / 'widget-store.log', REPO / 'init/var_store.c']
            table = scratch / 'widget-resources-24B156.json'
            table.write_text(json.dumps(inventory, indent=2) + '\n')
            built = scratch / 'resources'
            subprocess.run(['bash', HERE / 'prepare-ca-resources.sh', built], check=True,
                           env=dict(os.environ, A640_ICONRENDERING_RESOURCES='1',
                                    A640_RINGTONE_MANIFEST=str(seed / 'ringtone-resources-24B156.json'),
                                    A640_WIDGET_MANIFEST=str(table)))
            entries[HELPER] = entries[HELPER]._replace(data=(built / 'ca-resources').read_bytes())
            ROOT['write_root'](entries, scratch, staged / 'root.apfs')
            if ROOT['read_root'](staged / 'root.apfs') != entries:
                raise ValueError('RAM root readback differs')
            for path in (built / 'ca-resources', built / 'ca-resources-signature.json',
                         HERE / 'native-ca-resources.c', HERE / 'prepare-ca-resources.sh',
                         HERE / 'native-ca-resources.entitlements', Path(__file__), table, *extra):
                rel = 'ca-resources' if path.name == 'ca-resources' else 'diagnostic-source/' + path.name
                shutil.copyfile(path, staged / rel)
                if rel in manifest['native_sources']:
                    manifest['native_sources'][rel] = RECORD(staged / rel)
                if rel in manifest['files'] or rel not in manifest['native_sources']:
                    manifest['files'][rel] = RECORD(staged / rel)
            manifest['files']['root.apfs'] = RECORD(staged / 'root.apfs')
        if not live:
            manifest['bootargs'] = ' '.join(args)
            (staged / 'bootargs.txt').write_text(manifest['bootargs'] + '\n')
            manifest['files']['bootargs.txt'] = RECORD(staged / 'bootargs.txt')
        manifest['widget_test'] = {'reference': launcher['manifest_sha256'], 'overlay': not control,
                                   'launchservices': 'overlay digest' if live else 'rebuild in RAM'}
        (staged / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        launcher = {k: v for k, v in launcher.items() if not k.startswith('verified_')}
        if not live:
            launcher['limitation'] = 'Read-only UFS with the LaunchServices database rebuilt in RAM.'
        launcher.update(kit=str(out), manifest_sha256=RECORD(staged / 'manifest.json')['sha256'],
                        hardware_validation='24B156 widget renderer control.' if control else
                        '24B156 widget renderer candidate. Check the bindfs and renderer logs.')
        (staged / 'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        TOOLS['verify'](staged)
        staged.rename(out)
    print(launcher['manifest_sha256'], out / 'launcher.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('seed', type=Path)
    parser.add_argument('output', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--control', action='store_true', help='same RAM database rebuild without the widget overlay')
    mode.add_argument('--live', action='store_true', help='retain the interactive seed’s two archive slots and watcher')
    options = parser.parse_args()
    stage(options.seed.resolve(), options.output.resolve(), options.control, options.live)
