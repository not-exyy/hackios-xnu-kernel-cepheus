#!/usr/bin/env python3
"""Inventory the signed A640 AIR probe, its compiler and the source inputs used to build them."""
import configparser
from hashlib import sha256
import json
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
REPO = ROOT
PLUGIN = REPO / 'components/metal/plugin'


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def describe(path):
    try:
        name = str(path.relative_to(ROOT))
    except ValueError:
        name = str(path)
    return {'path': name, 'bytes': path.stat().st_size, 'sha256': digest(path)}


def command(*argv):
    return subprocess.check_output(argv, text=True).strip()


def check_pages(path):
    """Verify ldid's embedded arm64e SHA-256 CodeDirectory against the actual Mach-O bytes."""
    data = path.read_bytes()
    magic, cpu, subtype, _, count = struct.unpack_from('<5I', data)
    if (magic, cpu, subtype & 0xffffff) != (0xfeedfacf, 0x0100000c, 2):
        raise ValueError(f'{path}: expected a thin arm64e Mach-O')
    at = 32
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x1d:  # LC_CODE_SIGNATURE
            offset, length = struct.unpack_from('<II', data, at + 8)
            break
        at += size
    else:
        raise ValueError(f'{path}: no signature load command')
    sig = data[offset:offset + length]
    kind, total, n = struct.unpack_from('>III', sig)
    if kind != 0xfade0cc0 or total > length or len(sig) != length or any(sig[total:]):
        raise ValueError(f'{path}: malformed embedded signature')
    for index in range(n):
        slot, base = struct.unpack_from('>II', sig, 12 + 8 * index)
        if slot != 0:
            continue
        magic, size, _, _, hashes, _, _, pages, limit, width, impl, _, shift = struct.unpack_from('>9I4B', sig, base)
        cd = sig[base:base + size]
        if (magic, width, impl) != (0xfade0c02, 32, 2) or shift != 12 or len(cd) != size:
            raise ValueError(f'{path}: expected 4 KiB SHA-256 CodeDirectory')
        page = 1 << shift
        if limit != offset or pages != (limit + page - 1) // page or hashes + pages * width > len(cd):
            raise ValueError(f'{path}: inconsistent CodeDirectory page table')
        for i in range(pages):
            expected = cd[hashes + i * width:hashes + (i + 1) * width]
            actual = sha256(data[i * page:min((i + 1) * page, limit)]).digest()
            if actual != expected:
                raise ValueError(f'{path}: code page {i} differs from the CodeDirectory')
        return {'cdhash': sha256(cd).hexdigest()[:40], 'sha256_pages_verified': pages,
                'page_bytes': page, 'covered_macho_bytes': limit}
    raise ValueError(f'{path}: missing primary CodeDirectory')


def inventory(out):
    mesa = out / 'deps/build/mesa'
    build = mesa / 'build-arm64e'
    options = configparser.ConfigParser(interpolation=None, delimiters=('=',))
    options.read(build / 'meson-private/cmd_line.txt')
    result = out / 'cepheus-metal-api'
    bundle = out / 'HakiosMetal.bundle/HakiosMetal'
    library = out / 'a640.metallib'
    artifacts = (result, bundle, bundle.parent / 'Info.plist', library,
                 PLUGIN / 'out/ios-a640-mesa/libhakios-metal.a')
    patches = ('air-frontend', 'air-ir3', 'freedreno-darwin', 'darwin-sdk', 'ir3-round-default',
               'ir3-shift-split', 'ir3-ssbo-subdword')
    # Ask the same make fragment that linked the bundle for its ordered inputs.
    make = subprocess.run(['make', '-s', '-C', str(PLUGIN), '-f', '/dev/stdin', 'IOS_ARCH=arm64e',
                           'XNUDEPS=' + str(out / 'deps'), 'air_manifest_libs'],
                          input='include tools/compiler.mk\nair_manifest_libs:\n\t@echo $(HAKIOS_METAL_IOS_MESA_LIBS)\n',
                          text=True, check=True, capture_output=True)
    libs = shlex.split(make.stdout)
    original = REPO / 'build/cepheus-a640-vayu-port/metal-api'
    references = {
        PLUGIN / 'out/ios-a640/libhakios-metal.a': '344624f525fb766be21dfa9cdcd73cbb31759fd18279641a3f19301c6b446341',
        original / 'HakiosMetal.bundle/HakiosMetal': '0b103722cafea17fb66dba1878df6dca4129c60c9c8f04e1a7c716e7bf33f162',
        original / 'cepheus-metal-api': 'c100d6466003af9eaf1ec39d1098ab8a0b2b89b9f4adc6198c244697aa7042eb'
    }
    prior = []
    for path, known_sha in references.items():
        actual = digest(path) if path.is_file() else None
        prior.append({'path': str(path.relative_to(ROOT)), 'expected_sha256': known_sha,
                      'observed_sha256': actual, 'verified': actual == known_sha})
    if result.read_bytes().count(library.read_bytes()) != 1:
        raise ValueError('the executable must contain one unmodified copy of the generated MTLB')
    inputs = [HERE / f for f in ('native-metal-air-probe.m', 'native-metal-air-library.py',
                                  'prepare-metal-air-probe.sh', 'metal-air-manifest.py')]
    inputs += [PLUGIN / f for f in ('Makefile', 'tools/mk-mesa.sh', 'tools/compiler.mk', 'tools/kernels.mk',
                                    'plugin/HakiosMetalCA.m', 'plugin/HakiosMetal.plist', 'plugin/ca_paths.c')]
    for name in ('fill_id', 'tri_flat_vs', 'tri_flat_fs'):
        inputs.extend([PLUGIN / 'tools/kernels' / (name + '.ll'),
                       PLUGIN / 'tests/fixtures' / (name + '_bc.hpp')])
    inputs += sorted((PLUGIN / 'src').glob('*.cpp')) + sorted((PLUGIN / 'include/hakios-metal').glob('*.[hH]*'))
    air_files = [p for p in sorted((PLUGIN/'tools/mesa/air').rglob('*'))
                 if p.is_file() and '__pycache__' not in p.parts]
    recipe = HERE / 'prepare-metal-air-probe.sh'
    return {
        'target': {'os': 'iOS 27 24B156', 'arch': 'arm64e', 'gpu': 'Adreno 640', 'chip_id': '0x06040001',
                   'runtime_compiler': 'AIR to NIR to IR3', 'sdk': os.getenv('DARWIN_SDK', 'iPhoneOS16.5.sdk')},
        'rebuild': [str(recipe.relative_to(ROOT)), str(out), 'all'],
        'build_commands': recipe.read_text(),
        'upstream_hakios_git_head': command('git', '-C', str(REPO), 'rev-parse', 'HEAD'),
        'source_hashes': [describe(p) for p in inputs],
        'mesa': {'version': '25.0.7', 'release_tarball': describe(mesa / 'mesa-25.0.7.tar.xz'),
                 'patches_in_order': [describe(PLUGIN / 'tools/mesa' / (p + '.patch')) for p in patches],
                 'patch_set_stamp': (mesa/'mesa-25.0.7/.hakios-patches').read_text().strip(),
                 'air_frontend_inputs': [describe(p) for p in air_files],
                 'meson_options': dict(options['options']),
                 'meson_cross_file': (mesa / 'cross-arm64e.ini').read_text(),
                 'mesa_build_script': (PLUGIN / 'tools/mk-mesa.sh').read_text(),
                 'dependency_build_log': describe(mesa / 'ninja-arm64e.log'),
                 'archives_in_link_order': [describe(Path(p)) for p in libs if p.endswith('.a')],
                 'system_link_flags': [p for p in libs if p.startswith('-')]},
        'core_compile_commands_log': (out / 'plugin-build.log').read_text(),
        'ldid_code_directories': {str(p.relative_to(out)): check_pages(p) for p in (bundle, result)},
        'embedded_library': {'section': '__TEXT,__a640air', 'identical_to_file': True, 'bytes': library.stat().st_size,
                             'functions': {'fill_id': 'compute', 'tri_flat_vs': 'vertex', 'tri_flat_fs': 'fragment'}},
        'artifact_hashes': [describe(p) for p in artifacts], 'prior_blit_build': prior,
        'pass_line': 'CEPHEUS_AIR verified=1',
        'success_hold_line': 'CEPHEUS_AIR result=0 holding for diagnostic reset',
        'failure_hold_line': 'CEPHEUS_AIR result=1 holding for diagnostic reset'
    }


if __name__ == '__main__':
    if sys.argv[1] == '--verify-pages':
        print(json.dumps(check_pages(Path(sys.argv[2]))))
    else:
        path = Path(sys.argv[1]).resolve()
        (path / 'build-manifest.json').write_text(json.dumps(inventory(path), indent=2) + '\n')
