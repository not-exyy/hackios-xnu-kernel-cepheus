#!/usr/bin/env python3
"""Extend a verified cepheus Metal RAM kit with the signed MIUI audio DSP image."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy
import shutil
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]


def record(path):
    data = path.read_bytes()
    return {'bytes': len(data), 'sha256': sha256(data).hexdigest()}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('seed', type=Path)
    p.add_argument('output', type=Path)
    p.add_argument('--kernel', type=Path, required=True)
    p.add_argument('--build-log', type=Path, required=True)
    p.add_argument('--kconfig', type=Path, required=True)
    p.add_argument('--firmware', type=Path, required=True)
    p.add_argument('--arg', action='append', default=[])
    p.add_argument('--extra-rc', type=Path, help='test command to start before launchd')
    p.add_argument('--root-tool', type=Path, help='signed test binary to add in /bin')
    a = p.parse_args()
    seed, out = a.seed.resolve(), a.output.resolve()
    config = json.loads((seed/'launcher.json').read_text())
    manifest_path = seed/'manifest.json'
    if record(manifest_path)['sha256'] != config['manifest_sha256']:
        p.error('Seed manifest hash mismatch')
    manifest = json.loads(manifest_path.read_text())
    if manifest.get('stage') != 'native-ca':
        p.error('Expected a cepheus native Metal kit')
    for section in ('files', 'native_sources'):
        for name, row in manifest[section].items():
            if record(seed/name) != row:
                p.error(f'Seed changed at {name}')
    test_args = {'adsp', 'adsp_step', 'adsp_pause', 'adsp_new', 'adsp_wait', 'adsp_keep', 'sound', 'sound_secs',
                 'sound_below', 'sound_gain', 'sound_pause', 'speaker_probe', 'rec_sound', 'rec_sound_fed',
                 'bl_kernel_trace', 'keep_words'}
    words = dict(word.split('=', 1) if '=' in word else (word, None) for word in manifest['bootargs'].split())
    for option in a.arg or ('adsp=1', 'sound=4', 'sound_below=96', 'sound_gain=0'):
        key, sep, value = option.partition('=')
        if not sep or not value or key not in test_args or any(ch.isspace() for ch in value):
            p.error(f'Unexpected audio boot argument {option}')
        words[key] = value
    expected = {f'adsp.b{i:02}' for i in range(14)} | {'adsp.mdt'}
    firmware = {x.name: x for x in a.firmware.iterdir() if x.is_file() and re.fullmatch(r'adsp\.(mdt|b\d\d)', x.name)}
    if set(firmware) != expected or record(firmware['adsp.mdt'])['sha256'] != (
            'bfdc4aeddf9ca6229be8702ddf9c0b0c7839e6a93be0eb564a574812489cd5c4'):
        p.error('Expected the signed MIUI 12.5.1.0 cepheus ADSP image')
    apfs = runpy.run_path(str(TOP/'devices/cepheus/prepare-clock-root.py'))
    entries = apfs['read_root'](seed/'root.apfs')
    if '/fw' not in entries or any('/fw/' + name in entries for name in firmware):
        p.error('Expected an existing GPU firmware directory without ADSP files')
    for name in sorted(firmware):
        entries['/fw/' + name] = apfs['Entry'](0o100644, 0, 0, firmware[name].read_bytes())
    if a.root_tool:
        name = '/bin/' + a.root_tool.name
        if name in entries:
            p.error(f'RAM root already has {name}')
        entries[name] = apfs['Entry'](0o100755, 0, 0, a.root_tool.read_bytes())
    if a.extra_rc:
        rc = entries['/etc/rc']
        launchd = b'exec /sbin/launchd.darwin\n'
        if not rc.data.endswith(launchd):
            p.error('Unexpected RAM startup script')
        addition = a.extra_rc.read_bytes().rstrip(b'\n') + b'\n'
        entries['/etc/rc'] = rc._replace(data=rc.data.removesuffix(launchd) + addition + launchd)
    shutil.copytree(seed, out)
    with tempfile.TemporaryDirectory(dir=out.parent) as temp:
        apfs['write_root'](entries, Path(temp), out/'root.apfs')
    if apfs['read_root'](out/'root.apfs') != entries:
        raise ValueError('RAM root readback mismatch')
    for filename, source in [('kernel.macho', a.kernel), ('kernel-build.log', a.build_log), ('kconfig.h', a.kconfig)]:
        shutil.copyfile(source, out/filename)
    manifest['bootargs'] = ' '.join(key if value is None else f'{key}={value}' for key, value in words.items())
    (out/'bootargs.txt').write_text(manifest['bootargs'] + '\n')
    for name in ('root.apfs', 'kernel.macho', 'kernel-build.log', 'bootargs.txt', 'kconfig.h'):
        manifest['files'][name] = record(out/name)
    for rel in ('drivers/board/adsp.c', 'drivers/board/sound.c', 'drivers/board/cs35l41_cepheus.c',
                'drivers/board/cs35l41_cepheus.h', 'drivers/board/drivers.c', 'arch/arm64/kernel/loader_return.c'):
        name = 'diagnostic-source/' + rel
        (out/name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(TOP/rel, out/name)
        manifest['native_sources'][name] = record(out/name)
    for name in ('native-runtime.h',):
        rel = 'native-source/' + name
        shutil.copyfile(HERE/name, out/rel)
        manifest['native_sources'][rel] = record(out/rel)
    manifest['audio'] = {
        'firmware_origin': 'locally extracted Xiaomi MIUI 12.5.1.0 RFAMIXM NON-HLOS.bin',
        'firmware': {name: record(file) for name, file in sorted(firmware.items())},
        'speaker_origin': 'cepheus donor HakiOS Git 636fed351fb32628cf898d2a1fb2db79a5da8894',
    }
    manifest_path = out/'manifest.json'
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
    config.update(kit=str(out), manifest_sha256=record(manifest_path)['sha256'],
                  hardware_validation='Audio pending verification on this kit.')
    (out/'launcher.json').write_text(json.dumps(config, indent=2) + '\n')
    print(out)
    return 0


if __name__ == '__main__':
    sys.exit(main())
