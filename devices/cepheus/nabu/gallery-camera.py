#!/usr/bin/env python3
"""Build a Camera test or manual session, bound to the Mi 9 installation. No flashing."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess as sp
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]
UP = TOP
BASE = UP / 'build/cepheus-nabu'
KIT = BASE / 'a640-camera-longmic3-live-ro-kit-20261228'
TOOLS = BASE / 'a640-gallery-tools-20261228'
ARCHIVE_KERNEL = '992693e7cf126803c1e10d122a87bd582b9bec7ebe76e900df72eabc3d4944e6'
AUTO = BASE / 'a640-camera-longmic3-ro-kit-20261228'
sys.path.insert(0, str(HERE.parent))
boot = runpy.run_path(str(HERE.parent / 'boot-ufs.py'))
archive = runpy.run_path(str(HERE / 'gallery-archive.py'))
camera = runpy.run_path(str(HERE / 'prepare-camera-app.py'))
root = runpy.run_path(str(HERE.parent / 'prepare-clock-root.py'))
require = archive['require']
IMAGE = 'cepheus-ufs-loader.img'
SERIAL = os.environ.get('FASTBOOT_SERIAL')
MANIFEST = os.environ.get('CEPHEUS_CAMERA_MANIFEST_SHA256')
AUTOMATIC = 'd1b86e9e473223baa11f89ec1b3fbabdee05d84023e3d894620bdecf90c8c4c3'
SAVER = '5f4c9a5fefb21e92bc2702eb18653b5f10a75261b06d9058a74785799790bd2f'


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def verify_kit():
    require(SERIAL and MANIFEST and boot['MI9_PROOF'], 'Set FASTBOOT_SERIAL, CEPHEUS_CAMERA_MANIFEST_SHA256 and CEPHEUS_PROOF_SHA256')
    require(digest(KIT/'manifest.json') == MANIFEST, 'Wrong base kit')
    files = json.loads((KIT/'manifest.json').read_text())['files']
    for name in ('root.apfs', 'bootargs.txt', 'kernel.macho', 'platform.bin', 'identity.bin',
                 'gpt-install.bin', 'flashboot.apfs', 'ufs-install-proof.json', IMAGE):
        require(digest(KIT/name) == files[name]['sha256'], f'Bad kit file {name}')
    require(archive['V']['GPT_SHA256'] and files['gpt-install.bin']['sha256'] == archive['V']['GPT_SHA256'],
            'Set CEPHEUS_UFS_PROFILE for this installation')
    require(digest(KIT/IMAGE) == boot['VENUS_RX2'] and digest(KIT/'flashboot.apfs') == boot['CAMERA_BOOTSTRAP']
            and digest(KIT/'ufs-install-proof.json') == boot['MI9_PROOF']
            and digest(AUTO/'bootargs.txt') == AUTOMATIC, 'Wrong loader, install proof or automation')


def check_initial_loader(mode, slot, rows, loader_sha256):
    # Check the audited backups independently of slots.json.
    initial = slot == 0 and rows[0]['state'] == 'empty' and rows[1].get('generation') == 262
    require(mode != 'record' or initial, 'Automatic pair only for original empty library')
    if initial:
        expected = os.environ.get('CEPHEUS_GALLERY_INITIAL_LOADER_SHA256', '')
        require(re.fullmatch(r'[0-9a-f]{64}', expected), 'Set CEPHEUS_GALLERY_INITIAL_LOADER_SHA256')
        require(loader_sha256 == expected, 'Unexpected initial loader')


def witness(work):
    linked, binary = work/'media.raw', work/'camera-media'
    sdk = TOP/'firmware/tools/theos-sdks/iPhoneOS16.5.sdk'
    sp.run(['xcrun','clang','-arch','arm64e','-isysroot',sdk,'-mios-version-min=16.0',
            '-Wall','-Werror','-O2','-o',linked,HERE/'camera-media.c'],check=True)
    sp.run([UP/'arch/arm64/tools/pacstrip','macho',linked,binary],check=True,stdout=sp.DEVNULL)
    sp.run(['codesign','-fs','-','--timestamp=none',binary],check=True)
    sp.run(['codesign','--verify','--strict',binary],check=True)
    return binary.read_bytes()


def job(mode):
    if mode == 'manual':
        return ''
    if mode in ('photos','library','viewer'):
        # The 24B156 What's New sheet was observed at t=182 s on the restored library.
        extra = ' wait 27 tap 0.50 0.928' if mode!='photos' else ''
        if mode=='viewer':
            # 24B156 read-only boot. Dismiss notifications in RAM, open the photo,
            # then swipe left to the adjacent movie. No sharing or editing.
            extra += (' wait 10 tap 0.32 0.582 wait 9 tap 0.16 0.213'
                      ' wait 14 flick 0.81 0.50 0.16 0.50 400')
        return camera['DIRECT_OPEN'].replace('0.84 0.343','0.615 0.343') + extra + ' &'
    if mode == 'review':
        return camera['REAR_FIRST_PHOTO'].rsplit(' tap ',1)[0] + ' tap 0.139 0.935 &'
    return (camera['REAR_FIRST_PHOTO'] + ' wait 10 tap 0.314 0.935 wait 9 tap 0.50 0.828'
            + ' wait 22 tap 0.50 0.828 wait 13 ' + camera['HOME'] + ' &')


def make_root(folder,mode,saver):
    entries = root['read_root'](KIT/'root.apfs')
    rc = entries['/etc/rc']
    require(rc.data == camera['BASE'] + camera['EXEC'], 'Unknown manual startup')
    lines = []
    with tempfile.TemporaryDirectory() as work:
        if saver:
            require(digest(saver) == SAVER, 'Unverified archive saver')
            entries['/bin/camera-store'] = root['Entry'](0o100755,0,0,saver.read_bytes())
            if mode=='manual':
                lines.append('/hakios/bin/camera-store watch &')
        if mode != 'manual':
            entries['/bin/camera-media'] = root['Entry'](0o100755,0,0,witness(Path(work)))
            option=' save-pair' if mode=='record' else ''
            lines += ['/hakios/bin/camera-media'+option+' &',job(mode)]
        require(all(len(s.split()) <= 63 for s in lines),'Too many rc arguments')
        data = (camera['BASE'] if mode=='manual' else camera['RESOURCES'])
        data += ''.join(s+'\n' for s in lines).encode() + camera['EXEC']
        entries['/etc/rc'] = rc._replace(data=data)
        (folder/'rc').write_bytes(data)
        image = folder/'root.apfs'
        root['write_root'](entries, Path(work), image)
        require(root['read_root'](image) == entries, 'Root round trip failed')


def pack(folder, mode, writable, slot=None):
    args = ((KIT if mode=='manual' else AUTO)/'bootargs.txt').read_text().split()
    if mode=='manual':
        # These four defaults are zero for this kernel. Preserve every FTM5 prerequisite.
        for default in ('software_watchdog=0','cpufreq=0','ddr=0','sensors=0'):
            args.remove(default)
    if writable:
        args[args.index('ufs_write=0')] = 'ufs_write=1'
        require(slot in (0,1),'Missing archive slot')
        args.extend(['var_save_ms=200000','keep_words=store',f'gallery={slot+1}'])
    command = f'loader_return_after=0 epoch={int(time.time())} ' + ' '.join(args)
    require(len(command.encode())+124 <= 1023, 'Command line too long')
    (folder/'bootargs.txt').write_text(command+'\n')
    def item(name,blob):
        return struct.pack('<16sII',name.encode(),len(blob),0)+blob+bytes(-len(blob)%16)
    kernel = (TOOLS if writable else KIT)/'kernel.macho'
    if writable:
        require(digest(kernel)==ARCHIVE_KERNEL, 'Unexpected archive kernel')
    data = b''.join(item(name,path.read_bytes()) for name,path in [
        ('kernel',kernel), ('ramdisk',folder/'root.apfs'),
        ('identity',KIT/'identity.bin'), ('platform',KIT/'platform.bin')])
    data += item('cmdline',command.encode()+b'\0') + bytes(24)
    (folder/'run.xnup').write_bytes(struct.pack('<4sI',b'XNUP',len(data))+data)


def start(folder,image,headers,backup):
    serial = SERIAL
    def fb(*cmd, timeout=30):
        r = sp.run(['fastboot','-s',serial,*cmd],capture_output=True,timeout=timeout)
        msg=(r.stdout+r.stderr).decode(errors='replace')
        with (folder/'transport.log').open('a') as log:
            log.write(msg)
        if r.returncode or 'FAILED' in msg:
            if cmd[0]=='stage' and re.search(r'FAILED \(usb_write failed with status e00002ed\)\s*$',msg,re.M):
                raise boot['CameraStageStall'](msg)
            raise RuntimeError(msg)
        return msg
    require(sp.check_output(['fastboot','devices'],text=True,timeout=5).split()==[SERIAL,'fastboot']
            and 'product: cepheus' in fb('getvar','product').splitlines(),'Expected only stock Mi 9 Fastboot')
    fb('boot',str(image))
    serial='xnuloader'
    for _ in range(30):
        if sp.check_output(['fastboot','devices'],text=True,timeout=5).split()==[serial,'fastboot']:
            break
        time.sleep(1)
    archive['idle'](folder,KIT)
    if headers:
        v=archive['V']
        for pos,expected in [(v['FIRST']+i*v['SLOT_BYTES'],head) for i,head in enumerate(headers)] + [
                (pos,(backup/(name+'.bin')).read_bytes()) for name,pos in (
                ('system',0),('before',v['FIRST']-v['BLOCK']),('after',v['END']))]:
            require(archive['read_at'](folder,pos,v['BLOCK'])==expected, 'UFS changed since backup')
    boot['stage_camera'](fb,KIT,folder,True)
    fb('oem','run')
    (folder/'started.txt').write_text(str(time.time()))
    print('Started',folder,flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=['probe','record','manual','photos','library','viewer','review'])
    parser.add_argument('out',type=Path)
    parser.add_argument('--backup',type=Path)
    parser.add_argument('--zig',type=Path)
    parser.add_argument('--saver',type=Path)
    parser.add_argument('--boot',action='store_true')
    a=parser.parse_args()
    os.umask(0o077)
    verify_kit()
    writable=a.mode in ('record','manual')
    require(all(bool(x)==writable for x in (a.backup,a.zig,a.saver)),
            'Only record/manual require --backup, --zig and --saver')
    folder=a.out.resolve()
    folder.mkdir(parents=True,exist_ok=False)
    headers=None
    image=KIT/IMAGE
    if writable:
        meta=json.loads((a.backup/'slots.json').read_text())
        slot=min(range(2),key=lambda i:meta[i].get('generation',0))
        if a.mode=='record':
            require(slot==0 and meta[0]['state']=='empty' and meta[1]['generation']==262,
                    'Automatic pair only for original empty library')
        headers,rows=runpy.run_path(str(HERE/'venus-loader-archive.py'))['backup_headers'](slot,a.backup)
        for i,row in enumerate(rows):
            require(meta[i]['sha256']==digest(a.backup/f'archive-{i}.bin'), 'Backup changed')
        with tempfile.TemporaryDirectory() as tmp:
            blob,report=runpy.run_path(str(HERE/'build-venus-loader.py'))['build'](
                Path(tmp),a.zig.resolve(strict=True),False,slot,a.backup)
        require(report['storage']=='var_store' and report['archive']['slot']==slot
                and report['archive']['backups']==rows, 'Unexpected archive profile')
        check_initial_loader(a.mode, slot, rows, sha256(blob).hexdigest())
        image=folder/IMAGE
        image.write_bytes(blob)
        require(digest(image)==report['sha256']['boot_image'], 'Bad archive build')
        (folder/'openduet.json').write_text(json.dumps(report,indent=2)+'\n')
    make_root(folder,a.mode,a.saver)
    pack(folder,a.mode,writable,slot if writable else None)
    (folder/'profile.json').write_text(json.dumps(dict(mode=a.mode,write=writable,
        kernel=digest((TOOLS if writable else KIT)/'kernel.macho'),
        loader=digest(image),root=digest(folder/'root.apfs'),xnup=digest(folder/'run.xnup')),indent=2)+'\n')
    if a.boot:
        start(folder,image,headers,a.backup)


if __name__=='__main__':
    main()
