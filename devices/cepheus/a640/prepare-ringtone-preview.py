#!/usr/bin/env python3
"""Add the 24B156 Settings preview route to a separate, verified RAM kit."""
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
SOURCE = REPO / 'components/audio/inject_ringtone_preview.m'
LOCK = runpy.run_path(str(HERE / 'prepare-audio-lock.py'))
RECORD, ROOT = LOCK['RECORD'], LOCK['ROOT']
CONFIG = '/etc/inject.conf'
LIBRARY = '/lib/libhakios-ringtone-preview.dylib'
INSTALL_NAME = '/hakios' + LIBRARY
RULE = (INSTALL_NAME + ' Preferences\n').encode()


def build(scratch):
    sdk = TOP / 'firmware/tools/theos-sdks/iPhoneOS16.5.sdk'
    os.environ.setdefault('DEVELOPER_DIR', '/Applications/Xcode-beta.app/Contents/Developer')
    linked, binary = scratch / 'preview.link', scratch / Path(LIBRARY).name
    subprocess.run(['xcrun', 'clang', '-arch', 'arm64e', '-isysroot', sdk, '-mios-version-min=16.0',
                    '-O1', '-Wall', '-Wextra', '-Werror', '-fobjc-arc', '-dynamiclib', '-install_name',
                    INSTALL_NAME, '-framework', 'Foundation', SOURCE, '-o', linked], check=True)
    subprocess.run([REPO / 'arch/arm64/tools/pacstrip', 'macho', linked, binary],
                   check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', binary], check=True)
    subprocess.run(['codesign', '--verify', '--strict', binary], check=True)
    return binary


def stage(seed, out):
    if out.exists() or seed in out.parents:
        raise ValueError('Choose a new directory outside the seed')
    launcher, manifest = LOCK['verify'](seed)
    overlay = manifest.get('audio', {}).get('ringtone_overlay', {})
    required = {'adsp=1', 'sound=4', 'verify_launchd_cache=1', 'root_apfs=ufs_darwin', 'touchscreen=1'}
    if (manifest['stage'] != 'native-ca' or not required.issubset(manifest['bootargs'].split()) or
            len(overlay.get('files', {})) != 85 or len(overlay.get('alert_tones', {})) != 11 or
            'Ringtones/Radial-EncoreInfinitum.m4r' not in overlay['files']):
        raise ValueError('Expected the complete 24B156 interactive ringtone overlay')
    entries = ROOT['read_root'](seed / 'root.apfs')
    conf = entries[CONFIG]
    if (b'/hakios/bin/cepheus-ca-resources --audio-hal --ringtones' not in entries['/etc/rc'].data.splitlines()
            or LIBRARY in entries or INSTALL_NAME.encode() in conf.data or not conf.data.endswith(b'\n')
            or b' Preferences' not in conf.data or len(conf.data + RULE) >= 4096):
        raise ValueError('Unexpected Settings shim configuration or ringtone mount')
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        library = build(scratch)
        entries[LIBRARY] = ROOT['Entry'](0o100755, 0, 0, library.read_bytes())
        entries[CONFIG] = conf._replace(data=conf.data + RULE)
        staged = scratch / 'kit'
        shutil.copytree(seed, staged)
        ROOT['write_root'](entries, scratch, staged / 'root.apfs')
        if ROOT['read_root'](staged / 'root.apfs') != entries:
            raise ValueError('Unexpected change during RAM root packing')
        manifest['files']['root.apfs'] = RECORD(staged / 'root.apfs')
        for path in (SOURCE, Path(__file__), HERE / 'test-ringtone-preview.m'):
            rel = 'diagnostic-source/' + path.name
            (staged / rel).parent.mkdir(exist_ok=True)
            shutil.copyfile(path, staged / rel)
            manifest['files'][rel] = RECORD(staged / rel)
        manifest['audio']['settings_preview'] = {
            'seed_manifest_sha256': launcher['manifest_sha256'],
            'changed_paths': [CONFIG, LIBRARY], 'process': 'Preferences',
            'route': 'TLAlertSystemSoundController', 'library': RECORD(library),
        }
        (staged / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        kit = out.relative_to(TOP) if out.is_relative_to(TOP) else out
        launcher.update(kit=str(kit), manifest_sha256=RECORD(staged / 'manifest.json')['sha256'],
                        hardware_validation='Candidate. Check CEPHEUS_PREVIEW for short and long Settings previews.')
        (staged / 'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        LOCK['verify'](staged)
        staged.rename(out)
    print(launcher['manifest_sha256'], out / 'launcher.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('seed', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    stage(args.seed.resolve(), args.output.resolve())
