#!/usr/bin/env python3
"""Rebuild the diagnostic HAL and its hash-pinned RAM mount helper, offline."""
import argparse
from hashlib import sha256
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
SOURCE = REPO / 'components/audio/audio_plugin.c'
LOCK = runpy.run_path(str(HERE / 'prepare-audio-lock.py'))
RECORD, ROOT = LOCK['RECORD'], LOCK['ROOT']
DRIVER = '/lib/HakiosAudio.driver/HakiosAudio'
MIRROR = LOCK['SPEAKER']
HELPER = '/bin/cepheus-ca-resources'


def build_driver(directory):
    executable = directory / 'HakiosAudio'
    linked = directory / 'HakiosAudio.link'
    sdk = TOP / 'firmware/tools/theos-sdks/iPhoneOS16.5.sdk'
    os.environ.setdefault('DEVELOPER_DIR', '/Applications/Xcode-beta.app/Contents/Developer')
    subprocess.run(['xcrun', 'clang', '-arch', 'arm64e', '-isysroot', sdk, '-mios-version-min=16.0',
                    '-O1', '-DHAKIOS_IOS27', '-DHAKIOS_AUDIO_DIAGNOSTIC', '-bundle', '-framework',
                    'CoreFoundation', '-Wall', '-Wextra', '-Werror', SOURCE, '-o', linked], check=True)
    subprocess.run([REPO / 'arch/arm64/tools/pacstrip', 'macho', linked, executable],
                   check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', executable], check=True)
    subprocess.run(['codesign', '--verify', '--strict', executable], check=True)
    return executable


def build_helper(seed, scratch, old_hash, new_hash):
    # Give the ordinary resource builder a private tree. Only the pinned
    # driver hash changes in its source. Preserve any stock resource manifest.
    source = scratch / 'devices/cepheus/a640'
    source.mkdir(parents=True)
    for folder in ('arch', 'firmware'):
        (scratch / folder).symlink_to(TOP / folder, target_is_directory=True)
    for name in ('prepare-ca-resources.sh', 'native-ca-load-probe.c', 'native-ca-resources.entitlements',
                 'metal-air-manifest.py', 'coreimage-resources-24B156.json', 'iconrendering-resources-24B156.json'):
        shutil.copyfile(HERE / name, source / name)
    text = (HERE / 'native-ca-resources.c').read_text()
    if text.count(old_hash) != 1:
        raise ValueError('The helper source does not match the seed audio driver')
    (source / 'native-ca-resources.c').write_text(text.replace(old_hash, new_hash))
    inventory = seed / 'ringtone-resources-24B156.json'
    env = dict(os.environ, A640_ICONRENDERING_RESOURCES='1',
               A640_RINGTONE_MANIFEST=str(inventory) if inventory.is_file() else '')
    subprocess.run(['bash', source / 'prepare-ca-resources.sh', scratch / 'resources'], check=True, env=env)
    return source / 'native-ca-resources.c'


def stage(seed, out):
    launcher, manifest = LOCK['verify'](seed)
    if out.exists() or seed in out.parents:
        raise ValueError('Use a new output directory outside the seed')
    entries = ROOT['read_root'](seed / 'root.apfs')
    if (entries[DRIVER] != entries[MIRROR] or entries[HELPER].data != (seed / 'ca-resources').read_bytes() or
            b'--audio-hal' not in entries['/etc/rc'].data or 'sound=4' not in manifest['bootargs'].split()):
        raise ValueError('Expected an installed HAL mirror and active speaker profile')
    old_hash = sha256(entries[DRIVER].data).hexdigest()
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        driver = build_driver(scratch)
        digest = RECORD(driver)
        helper_source = build_helper(seed, scratch, old_hash, digest['sha256'])
        helper = scratch / 'resources/ca-resources'
        if digest['sha256'].encode() not in helper.read_bytes():
            raise ValueError('Driver hash absent from rebuilt helper')
        for path in (DRIVER, MIRROR):
            entries[path] = entries[path]._replace(data=driver.read_bytes())
        entries[HELPER] = entries[HELPER]._replace(data=helper.read_bytes())
        staged = scratch / 'kit'
        shutil.copytree(seed, staged)
        ROOT['write_root'](entries, scratch, staged / 'root.apfs')
        if ROOT['read_root'](staged / 'root.apfs') != entries:
            raise ValueError('RAM root differs from expected contents after packing')
        for path, target in ((helper, 'ca-resources'), (helper_source, 'diagnostic-source/native-ca-resources.c'),
                             (scratch / 'resources/ca-resources-signature.json',
                              'diagnostic-source/ca-resources-signature.json'),
                             (SOURCE, 'diagnostic-source/audio_plugin.c')):
            shutil.copyfile(path, staged / target)
            manifest['files'][target] = RECORD(staged / target)
            if target in manifest['native_sources']:
                manifest['native_sources'][target] = manifest['files'][target]
        manifest['files']['root.apfs'] = RECORD(staged / 'root.apfs')
        manifest['audio']['hal_trace'] = {
            'seed_manifest_sha256': launcher['manifest_sha256'],
            'changed_paths': [DRIVER, MIRROR, HELPER], 'driver': digest,
            'source': RECORD(SOURCE), 'defines': ['HAKIOS_IOS27', 'HAKIOS_AUDIO_DIAGNOSTIC'],
        }
        (staged / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        launcher.update(kit=str(out), manifest_sha256=RECORD(staged / 'manifest.json')['sha256'],
                        hardware_validation='Diagnostic only. Check CEPHEUS_HAL lifecycle messages.')
        (staged / 'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        LOCK['verify'](staged)
        staged.rename(out)
    print('Diagnostic driver', digest['sha256'])
    print(launcher['manifest_sha256'], out / 'launcher.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('seed', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    stage(args.seed.resolve(), args.output.resolve())
