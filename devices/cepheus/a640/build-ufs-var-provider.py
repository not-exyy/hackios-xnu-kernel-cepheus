#!/usr/bin/env python3
"""Offline Mi 9 A640 provider build. The default reproduces the read-only binary.
--archive opts into the two var_store slots only. Does not package RX2 or use USB.
"""
from argparse import ArgumentParser
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import ufs_var

BASE = HERE.parent/'uboot'
UBOOT_URL = 'https://github.com/u-boot/u-boot.git'
DARWIN_READ_ONLY = 'd5e16615851391ee471b5f7226c48e4724681dbac938d5a9b1842973b137bb92'
EFI = 'lib/efi_loader/efi_disk.c'
UFS = 'drivers/ufs/ufs-uclass.c'
HEADER = 'include/cepheus-var-provider.h'
PROFILE = 'include/cepheus-ufs-profile.h'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def require(ok, problem):
    if not ok:
        raise SystemExit(problem)


def run(*args, log=None):
    if log is None:
        subprocess.run(args, check=True)
    else:
        with log.open('wb') as stream:
            subprocess.run(args, stdout=stream, stderr=subprocess.STDOUT, check=True)


def make(dest, log, linux):
    os.environ.update(SOURCE_DATE_EPOCH='1783381843', KBUILD_BUILD_USER='hakios',
                      KBUILD_BUILD_HOST='local', LC_ALL='C')
    run(os.environ.get('MAKE', 'make' if linux else 'gmake'), '-C', dest/'src', '-s', 'O='+str(dest/'out'),
        'CROSS_COMPILE='+os.environ.get('CROSS_COMPILE', 'aarch64-linux-gnu-' if linux else 'aarch64-elf-'), 'cmd_check_local_export=true',
        'NO_SDL=1', '-j'+os.environ.get('JOBS','8'), 'all', log=dest/log)


def build(dest, archive, source, profile, pins, linux):
    require(not dest.exists(), 'Choose a new output directory')
    run('bash', BASE/'rebuild.sh', source, dest)
    run(sys.executable, BASE/'verify.py', dest/'out', '--profile', profile)
    src = dest/'src'
    run(sys.executable, HERE/'prepare-rsc-trace.py', 'uboot', src, '--lease')
    make(dest, 'trace-build.log', linux)
    require(sha(dest/'out/u-boot.bin') == pins['read-only'], 'Unexpected read-only A640 provider')
    if archive:
        shutil.copyfile(dest/'out/u-boot.bin',dest/'readonly.bin')
        run('git','-C',src,'apply',HERE/'ufs-var-provider.patch')
        shutil.copyfile(HERE/'ufs-var-provider.h',src/HEADER)
        (src/PROFILE).write_text(ufs_var.provider_header())
        make(dest, 'var-build.log', linux)


def validate(dest, archive, pins):
    out = dest/'out'
    binary = (out/'u-boot.bin').read_bytes()
    require(sha(out/'u-boot.bin') == pins['var_store' if archive else 'read-only'], 'Provider binary differs')
    baseline = pins['baseline']
    for file in ('u-boot.dtb', '.config'):
        require(sha(out/file) == baseline[file]['sha256'], 'Provider differs: '+file)
    require(binary.endswith((out/'u-boot.dtb').read_bytes()) and
            uuid.UUID('16b04d71-6bb8-4419-9ecb-dfa4b457e814').bytes_le in binary, 'Missing control DTB or GPU lease GUID')
    files = ['out/u-boot.bin', 'out/u-boot.dtb', 'out/.config', 'src/'+EFI, 'src/'+UFS]
    recipes = ['build-ufs-var-provider.py','prepare-rsc-trace.py','rsc-trace.h','rsc-trace-uboot.h']
    policy = dict(mode='read-only')
    if archive:
        require(sha(dest/'readonly.bin') == pins['read-only'], 'Missing read-only baseline')
        files.extend(['readonly.bin','src/'+HEADER,'src/'+PROFILE])
        recipes.extend(['../ufs_var.py','../board.dts','ufs-var-provider.patch','ufs-var-provider.h','test-ufs-var-provider.py'])
        policy = dict(mode='var_store', lun=0, gpt_index=32, block_bytes=ufs_var.BLOCK,
                      first_lba=ufs_var.DARWIN_FIRST + ufs_var.FIRST // ufs_var.BLOCK,
                      end_lba_exclusive=ufs_var.DARWIN_FIRST + ufs_var.END // ufs_var.BLOCK,
                      slot_blocks=ufs_var.SLOT_BYTES // ufs_var.BLOCK,
                      max_transfer_blocks=1024, operation='WRITE10 FUA',
                      gpt_snapshot_sha256=ufs_var.GPT_SHA256)
    test = HERE/'test-ufs-var-provider.py' if archive else BASE/'test-policy.py'
    result = subprocess.run([sys.executable,test,dest/'src'],capture_output=True,check=False)
    if result.returncode:
        raise SystemExit((result.stdout+result.stderr).decode(errors='replace'))
    print(result.stdout.decode().strip())
    return dict(variant='cepheus-uboot-rsc-lease-'+('archive-only' if archive else 'read-only'),
                hardware_validation='pending', policy=policy,
                files={name:dict(bytes=(dest/name).stat().st_size,sha256=sha(dest/name)) for name in files},
                sources={name:sha(HERE/name) for name in recipes},
                host_policy_sha256=hashlib.sha256(result.stdout).hexdigest()), result.stdout


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('destination',type=Path)
    parser.add_argument('--uboot-source', default=UBOOT_URL, help='U-Boot repository URL or local checkout')
    parser.add_argument('--archive',action='store_true',help='allow only the checked var_store EFI partition path')
    parser.add_argument('--verify',action='store_true',help='check an existing provider without rebuilding')
    args = parser.parse_args()
    require(__debug__ and not os.environ.get('PYTHONOPTIMIZE'), 'Assertions must be enabled')
    if args.archive:
        require(ufs_var.GPT_SHA256 and ufs_var.PROVIDER_SHA256,
                '--archive requires CEPHEUS_UFS_PROFILE with a pinned GPT and provider_sha256')
    dest = args.destination.resolve()
    manifest = dest/'manifest.json'
    linux = sys.platform.startswith('linux')
    if linux:
        profile = BASE/'ubuntu-24.04.json'
        pins = json.loads(profile.read_text())
    else:
        profile = BASE/'baseline.json'
        pins = {'baseline': json.loads(profile.read_text()),
                'read-only': DARWIN_READ_ONLY}
    if args.archive:
        pins['var_store'] = ufs_var.PROVIDER_SHA256
    if not args.verify:
        build(dest, args.archive, args.uboot_source, profile, pins, linux)
    spec, log = validate(dest, args.archive, pins)
    if args.verify:
        require(json.loads(manifest.read_text()) == spec and (dest/'host-policy.log').read_bytes() == log,
                'Provider manifest or test report differs')
    else:
        (dest/'host-policy.log').write_bytes(log)
        manifest.write_text(json.dumps(spec,indent=2)+'\n')
    print(sha(manifest),manifest)


if __name__ == '__main__':
    main()
