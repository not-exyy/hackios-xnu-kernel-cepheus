#!/usr/bin/env python3
"""Stage stock ringtone previews for a read-only 24B156 RAM boot."""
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
STOCK_RINGTONE_COUNT = 85
STOCK_ALERT_TONE_COUNT = 11
COMMAND = b'/hakios/bin/cepheus-ca-resources --audio-hal\n'
LAUNCH = b'exec /sbin/launchd.darwin\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('seed', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--status-tool', type=Path)
    parser.add_argument('--status-rc', type=Path)
    parser.add_argument('--trace-previews', action='store_true', help='log lookups of EncoreInfinitum tone assets')
    args = parser.parse_args()
    if bool(args.status_tool) != bool(args.status_rc):
        parser.error('Supply both the optional audio status tool and its startup commands')
    seed, out = args.seed.resolve(), args.output.resolve()
    if out.exists() or seed in out.parents:
        parser.error('Choose a new kit outside the seed')
    verify = runpy.run_path(str(HERE/'prepare-audio-lock.py'))['verify']
    launcher, manifest = verify(seed)
    record = runpy.run_path(str(HERE/'prepare-audio-kit.py'))['record']
    apfs = runpy.run_path(str(TOP/'devices/cepheus/prepare-clock-root.py'))
    entries = apfs['read_root'](seed/'root.apfs')
    bootstrap = apfs['read_root'](seed/'flashboot.apfs', 'Boot')
    stage = '/cepheus-audio'
    rc = entries['/etc/rc']
    if (manifest['stage'] != 'native-ca' or not manifest.get('audio') or
            rc.data.count(COMMAND) != 1 or not rc.data.endswith(LAUNCH) or
            stage in bootstrap or 'sound=4' not in manifest['bootargs'].split()):
        parser.error('Expected an interactive 24B156 speaker kit with its verified HAL overlay')

    ipsw = TOP/'firmware/ios27-24B156/rootfs'
    assets = (
        ('Library/Ringtones', '*.m4r', STOCK_RINGTONE_COUNT, 'files'),
        ('System/Library/PrivateFrameworks/ToneLibrary.framework/AlertTones/EncoreInfinitum',
         '*.caf', STOCK_ALERT_TONE_COUNT, 'alert_tones'),
    )
    bootstrap[stage] = apfs['Entry'](0o40755, 0, 0, None)
    inventory = {'origin': 'local iPhone12,1 24B156 IPSW'}
    for location, pattern, count, key in assets:
        directory = ipsw/location
        tones = sorted(directory.glob(pattern))
        if len(tones) != count or any(not path.is_file() or path.is_symlink() for path in tones):
            parser.error(f'Expected the complete stock 24B156 directory at {location}')
        bootstrap[stage + '/' + directory.name] = bootstrap[stage]
        inventory[key] = {}
        for path in tones:
            rel = directory.name + '/' + path.name
            inventory[key][rel] = record(path)
            bootstrap[stage + '/' + rel] = apfs['Entry'](0o100644, 0, 0, path.read_bytes())
    rc_data = rc.data.replace(COMMAND, COMMAND.rstrip() + b' --ringtones\n')
    if args.status_tool:
        subprocess.run(['codesign', '--verify', '--strict', args.status_tool], check=True)
        tool = '/bin/' + args.status_tool.name
        if tool in entries:
            parser.error('Audio status tool already in the RAM kit')
        entries[tool] = apfs['Entry'](0o100755, 0, 0, args.status_tool.read_bytes())
        rc_data = rc_data.removesuffix(LAUNCH) + args.status_rc.read_bytes().rstrip() + b'\n' + LAUNCH
    entries['/etc/rc'] = rc._replace(data=rc_data)

    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        table = scratch/'ringtone-resources-24B156.json'
        table.write_text(json.dumps(inventory, indent=2) + '\n')
        built = scratch/'resources'
        subprocess.run(['bash', HERE/'prepare-ca-resources.sh', built], check=True,
                       env=dict(os.environ, A640_ICONRENDERING_RESOURCES='1',
                                A640_RINGTONE_MANIFEST=str(table)))
        helper = '/bin/cepheus-ca-resources'
        old = entries[helper]
        entries[helper] = old._replace(data=(built/'ca-resources').read_bytes())
        staged = scratch/'kit'
        shutil.copytree(seed, staged)
        apfs['write_root'](entries, scratch, staged/'root.apfs')
        if apfs['read_root'](staged/'root.apfs') != entries:
            raise ValueError('RAM root round trip changed its entries')
        boot = scratch/'boot'
        boot.mkdir()
        apfs['write_root'](bootstrap, boot, staged/'flashboot.apfs', 'Boot')
        if (staged/'flashboot.apfs').stat().st_size >= (63 << 20):
            raise ValueError('Bootstrap exceeds the verified RX2 download size')
        if apfs['read_root'](staged/'flashboot.apfs', 'Boot') != bootstrap:
            raise ValueError('RAM bootstrap round trip changed its entries')
        original_seed = launcher['manifest_sha256']
        for path, rel in ((built/'ca-resources', 'ca-resources'),
                          (table, 'ringtone-resources-24B156.json'),
                          (built/'ca-resources-signature.json', 'diagnostic-source/ca-resources-signature.json'),
                          (HERE/'native-ca-resources.c', 'diagnostic-source/native-ca-resources.c')):
            shutil.copyfile(path, staged/rel)
            manifest['files'][rel] = record(staged/rel)
            if rel in manifest['native_sources']:
                manifest['native_sources'][rel] = manifest['files'][rel]
        for name in ('root.apfs', 'flashboot.apfs'):
            manifest['files'][name] = record(staged/name)
        if args.trace_previews:
            if any(word.startswith(('trace_open=', 'trace_open_path=')) for word in manifest['bootargs'].split()):
                parser.error('Seed already has pathname tracing')
            manifest['bootargs'] += (' trace_open=Preferences,audiomxd,mediaplaybackd,mediaparserd,SpringBoard'
                                     ' trace_open_path=EncoreInfinitum')
            (staged/'bootargs.txt').write_text(manifest['bootargs'] + '\n')
            manifest['files']['bootargs.txt'] = record(staged/'bootargs.txt')
        manifest['audio']['ringtone_overlay'] = {'seed_manifest_sha256': original_seed, **inventory}
        (staged/'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        launcher.update(kit=str(out), manifest_sha256=record(staged/'manifest.json')['sha256'],
                        hardware_validation='Read-only ringtone overlay ready for a live test.')
        (staged/'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        verify(staged)
        staged.rename(out)
    print(out)


if __name__ == '__main__':
    main()
