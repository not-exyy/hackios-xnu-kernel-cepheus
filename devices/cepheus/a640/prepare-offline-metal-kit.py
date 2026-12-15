#!/usr/bin/env python3
"""Package an offline Metal candidate with the pinned touch-capable XNU kernel.

This command never opens USB or changes a device. Hardware validation remains
separate from packaging and Mach-O CodeDirectory verification.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
PORT = ROOT / 'build/cepheus-a640-vayu-port'


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def verify_kit(path):
    spec = json.loads((path/'manifest.json').read_text())
    for section in ('files', 'native_sources'):
        for name, row in spec.get(section, {}).items():
            file = path/name
            if file.stat().st_size != row['bytes'] or digest(file) != row['sha256']:
                raise ValueError('Kernel kit hash mismatch: ' + str(file))
    words = spec['bootargs'].split()
    for required in ('touchscreen=1', 'metal=1', 'adreno_native=7', 'ufs_write=0', 'root_apfs=ufs_darwin'):
        key = required.split('=')[0] + '='
        if [word for word in words if word.startswith(key)] != [required]:
            raise ValueError('Unexpected kernel kit profile: ' + required)
    return spec


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', type=Path, help='new candidate directory')
    parser.add_argument('--bundle', required=True, type=Path, help='arm64e A640 HakiosMetal.bundle')
    parser.add_argument('--kernel-kit', type=Path, default=PORT/'native-ca-touch-kit2')
    parser.add_argument('--stage', choices=('native-ca', 'native-metal-texture'), default='native-ca')
    parser.add_argument('--probe', type=Path, help='signed texture probe for native-metal-texture')
    parser.add_argument('--automated', action='store_true', help='use the Home/Settings replay instead of physical input')
    args = parser.parse_args()
    destination, kernel, bundle = args.destination.resolve(), args.kernel_kit.resolve(), args.bundle.resolve()
    if destination.exists():
        parser.error('Choose a new candidate directory')
    if args.stage == 'native-metal-texture' and not args.probe:
        parser.error('--probe is required for native-metal-texture')
    if args.stage != 'native-ca' and args.automated:
        parser.error('--automated applies only to native-ca')
    verify_kit(kernel)
    signatures = runpy.run_path(str(HERE/'metal-air-manifest.py'))
    signature = signatures['check_pages'](bundle/'HakiosMetal')
    if args.probe:
        signatures['check_pages'](args.probe.resolve())
    destination.mkdir(parents=True)
    for name in ('kernel.macho', 'kernel-build.log', 'kconfig.h', 'a640.config'):
        shutil.copy2(kernel/name, destination/name)
    shutil.copytree(kernel/'native-source', destination/'native-source')
    environment = dict(os.environ)
    # Do not inherit settings from a previous hardware diagnostic shell.
    for key in list(environment):
        if key.startswith(('A640_NATIVE_', 'A640_CA_')):
            del environment[key]
    values = {
        'A640_NATIVE_LOADER': kernel/'cepheus-ufs-loader.img',
        'A640_NATIVE_METAL': bundle,
    }
    environment.update({key: str(value) for key, value in values.items()})
    environment['A640_NATIVE_LOADER_SHA256'] = digest(values['A640_NATIVE_LOADER'])
    environment['A640_NATIVE_METAL_SHA256'] = digest(bundle/'HakiosMetal')
    if args.stage == 'native-ca':
        scenario = HERE/('ca-scenario.rc' if args.automated else 'ca-interactive.rc')
        helper, cpu = kernel/'ca-resources', kernel/'ca-load-probe'
        environment.update({
            'A640_CA_TOUCH': '1',
            'A640_CA_SCENARIO': str(scenario), 'A640_CA_SCENARIO_SHA256': digest(scenario),
            'A640_CA_RESOURCES': str(ROOT/'firmware/ios27-24B156/rootfs/System/Library/PrivateFrameworks/RenderBox.framework'),
            'A640_CA_COREIMAGE': str(ROOT/'firmware/ios27-24B156/rootfs/System/Library/Frameworks/CoreImage.framework'),
            'A640_CA_HELPER': str(helper), 'A640_CA_HELPER_SHA256': digest(helper),
            'A640_CA_CPU': str(cpu), 'A640_CA_CPU_SHA256': digest(cpu),
        })
        if (kernel/'iconrendering-resources-24B156.json').is_file():
            environment['A640_CA_ICONRENDERING'] = str(
                ROOT/'firmware/ios27-24B156/rootfs/System/Library/PrivateFrameworks/IconRendering.framework')
    else:
        probe = args.probe.resolve()
        environment.update(A640_NATIVE_PROBE=str(probe), A640_NATIVE_PROBE_SHA256=digest(probe))
    subprocess.run([sys.executable, HERE/'prepare-kit.py',
                    ROOT/'build/cepheus-24B156-ufs-buttons-v2',
                    destination, args.stage], env=environment, cwd=ROOT, check=True)
    provenance = {
        'hardware_validation': 'pending', 'stage': args.stage,
        'kernel_kit': str(kernel), 'kernel_manifest_sha256': digest(kernel/'manifest.json'),
        'metal_bundle': str(bundle), 'metal_sha256': digest(bundle/'HakiosMetal'),
        'metal_code_directory': signature,
        'interactive': args.stage == 'native-ca' and not args.automated,
        'touchscreen': int(args.stage == 'native-ca'),
        'system': '/dev/ufs_darwin', 'ufs_write': 0,
    }
    (destination/'offline-provenance.json').write_text(json.dumps(provenance, indent=2)+'\n')
    if args.stage == 'native-ca':
        launcher = {
            'kit': str(destination), 'manifest_sha256': digest(destination/'manifest.json'),
            'touchscreen': 1, 'interactive': not args.automated,
            'hardware_validation': 'pending',
            'limitation': 'Offline candidate; new Metal code awaits Mi 9 validation. Bounded 300-second RAM boot.',
        }
        (destination/'launcher.json').write_text(json.dumps(launcher, indent=2)+'\n')
    print('Prepared offline candidate:', destination)
    print('Hardware validation: pending')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        raise SystemExit(str(error))
