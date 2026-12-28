#!/usr/bin/env python3
"""Repack a cepheus RAM kit with the reviewed RX2 and Metal backports."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import runpy
import shutil
import sys
import tempfile

TOP = Path(__file__).resolve().parents[3]
GRAPHICS_COMMITS = ('e4acfe4', '850dea4', '3faffea', 'e8b8e3b')
LOADER_COMMITS = ('f4846c5', '218e7ff')
METAL_PATH = '/lib/HakiosMetal.bundle/'
SLOT_RANGE = {'first': 8 << 30, 'end': 12 << 30}


def describe(data):
    return {'bytes': len(data), 'sha256': sha256(data).hexdigest()}


def load_json(path):
    return json.loads(path.read_bytes())


def save_json(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n')


def prepare(seed, output, loader, graphics):
    config = load_json(seed/'launcher.json')
    manifest_bytes = (seed/'manifest.json').read_bytes()
    if describe(manifest_bytes)['sha256'] != config['manifest_sha256']:
        raise ValueError('Seed manifest hash mismatch')
    manifest = json.loads(manifest_bytes)
    if manifest['stage'] != 'native-ca' or 'metal=1' not in manifest['bootargs'].split():
        raise ValueError('Expected a native Metal kit')
    for section in ('files', 'native_sources'):
        for name, row in manifest[section].items():
            if describe((seed/name).read_bytes()) != row:
                raise ValueError(f'Seed changed at {name}')

    writable = config.get('persistent_data') is True
    expected_mode = 'var_store' if writable else 'read-only'
    loader_info = load_json(loader/'manifest.json')
    policy = loader_info['policy']
    if (policy['mode'] != expected_mode or ('ufs_write=1' in manifest['bootargs'].split()) != writable
            or manifest.get('storage_write') != (SLOT_RANGE if writable else None)
            or loader_info['commits'] != list(LOADER_COMMITS)
            or loader_info['lease_seconds'] != 300 or loader_info['persist_logs']):
        raise ValueError('RX2 policy differs from the seed kit')
    if writable:
        from ufs_var import GPT_SHA256, LOADER_SHA256S, DARWIN_FIRST, BLOCK
        if (not GPT_SHA256 or policy['operation'] != 'WRITE10 FUA' or policy['gpt_snapshot_sha256'] != GPT_SHA256
                or manifest['files']['gpt-install.bin']['sha256'] != GPT_SHA256
                or loader_info['image_sha256'] not in LOADER_SHA256S
                or policy['block_bytes'] != BLOCK or policy['lun'] != 0 or policy['gpt_index'] != 32
                or policy['first_lba'] != DARWIN_FIRST + SLOT_RANGE['first'] // BLOCK
                or policy['end_lba_exclusive'] != DARWIN_FIRST + SLOT_RANGE['end'] // BLOCK
                or policy['slot_blocks'] * policy['block_bytes'] * 2 != SLOT_RANGE['end'] - SLOT_RANGE['first']):
            raise ValueError('RX2 archive guard differs from the verified geometry')
    image = (loader/'cepheus-ufs-loader.img').read_bytes()
    efi = (loader/'rx2/loader.efi').read_bytes()
    if describe(image)['sha256'] != loader_info['image_sha256'] or describe(efi)['sha256'] != loader_info['rx2_sha256']:
        raise ValueError('RX2 payload hash mismatch')

    apfs = runpy.run_path(str(TOP/'devices/cepheus/prepare-clock-root.py'))
    entries = apfs['read_root'](seed/'root.apfs')
    metal = entries[METAL_PATH + 'HakiosMetal']
    bundle = graphics/'HakiosMetal.bundle'
    executable = (bundle/'HakiosMetal').read_bytes()
    cache = load_json(seed/'metal-cache-seed.json')
    identity = load_json(graphics/'cache-identity.json')
    if (cache != identity['verified_original_seed']
            or describe(metal.data)['sha256'] != identity['original_bundle_sha256']
            or describe(executable)['sha256'] != identity['new_bundle_sha256']
            or entries[METAL_PATH + 'Info.plist'].data != (bundle/'Info.plist').read_bytes()):
        raise ValueError('Bundle or shader cache provenance mismatch')
    stages = {Path(path).name: describe(entry.data) for path, entry in entries.items()
              if Path(path).name in cache['stages']}
    if stages != cache['stages']:
        raise ValueError('RAM root shader cache hash mismatch')
    entries[METAL_PATH + 'HakiosMetal'] = metal._replace(data=executable)

    if output.exists():
        raise FileExistsError(output)
    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        directory = Path(temp)
        staged = directory/'kit'
        shutil.copytree(seed, staged)
        apfs['write_root'](entries, directory, staged/'root.apfs')
        if apfs['read_root'](staged/'root.apfs') != entries:
            raise ValueError('RAM root round trip changed its entries')
        (staged/'cepheus-ufs-loader.img').write_bytes(image)
        for name in ('root.apfs', 'cepheus-ufs-loader.img'):
            manifest['files'][name] = describe((staged/name).read_bytes())

        snapshots = {
            'HakiosMetal': bundle/'HakiosMetal',
            'HakiosMetalCA.m': graphics/'after/plugin/HakiosMetalCA.m',
            'texture.cpp': graphics/'src/texture.cpp',
            'render.cpp': graphics/'src/render.cpp',
            'upstream/graphics.patch': graphics/'graphics.patch',
            'upstream/cache-identity.json': graphics/'cache-identity.json',
            'upstream/rx2.json': loader/'manifest.json',
            'upstream/loader-build.log': loader/'loader-build.log',
            'upstream/loader.efi': loader/'rx2/loader.efi',
        }
        for name, source in snapshots.items():
            rel = 'diagnostic-source/' + name
            (staged/rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, staged/rel)
            manifest['native_sources'][rel] = describe((staged/rel).read_bytes())
        manifest['upstream_backports'] = {
            'common': 'e0a081a',
            'source': 'https://github.com/oosexgang/hakios-xnu-kernel',
            'seed_manifest_sha256': config['manifest_sha256'],
            'loader': list(LOADER_COMMITS),
            'graphics': list(GRAPHICS_COMMITS),
            'metal_sha256': identity['new_bundle_sha256'],
            'shader_cache_generation': identity['stage_generation'],
        }
        save_json(staged/'manifest.json', manifest)
        config.update(kit=str(output),
                      manifest_sha256=describe((staged/'manifest.json').read_bytes())['sha256'],
                      hardware_validation='RX2 and Metal backports staged. Live verification pending.',
                      limitation=('Only the two HakiOS data archive slots accept writes.' if writable
                                  else 'UFS is read-only.'))
        save_json(staged/'launcher.json', config)
        staged.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('seed', 'output', 'loader', 'graphics'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(TOP/'devices/cepheus'))
    try:
        prepare(*(getattr(args, name).resolve() for name in ('seed', 'output', 'loader', 'graphics')))
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    print(args.output)


if __name__ == '__main__':
    main()
