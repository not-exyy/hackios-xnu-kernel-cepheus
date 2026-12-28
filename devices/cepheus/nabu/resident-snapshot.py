#!/usr/bin/env python3
"""Read only the assigned area and guard blocks. No commands to change storage."""
from hashlib import sha256
from pathlib import Path
import argparse
import os
import runpy
import subprocess as sp
import tempfile
import time

HERE=Path(__file__).resolve().parent
profile=runpy.run_path(str(HERE/'gallery-camera.py'))
arc=profile['archive']
kit=profile['KIT']
require=arc['require']
sizes={'window':(192<<20)+8192, 'recovery':64<<20, 'boot':128<<20}


def read(directory,region):
    directory.mkdir(mode=0o700,parents=True,exist_ok=True)
    require(not directory.is_symlink() and directory.stat().st_mode & 0o077==0,'Private directory required')
    arc['idle'](directory,kit)
    f=directory/(region+'.partial')
    dest=directory/(region+'.bin')
    require(not dest.exists() and not f.is_symlink(),'Use a new backup')
    with tempfile.TemporaryDirectory() as work:
        tool,usb=Path(work)/'resident-read',Path(work)/'usb'
        arc['build_tool']('resident-read',tool)
        arc['build_tool']('rx2-camera-usb',usb)
        def identity():
            return sp.check_output([usb],text=True,timeout=4).strip()
        port=identity().split(':')[1]
        for attempt in range(45):
            res=sp.run([tool,region,f],capture_output=True,timeout=100,text=True)
            if not res.returncode:
                break
            print(res.stderr.strip(),flush=True)
            require('failed at ' in res.stderr and '0xe00002ed' in res.stderr and attempt<44,res.stderr)
            old=identity()
            require(old.split(':')[1]==port,'Port changed')
            sp.run([usb,'--recover',old],check=True,timeout=8)
            time.sleep(1.7)
            fresh=identity()
            require(fresh!=old and fresh.split(':')[1]==port,'RX2 reconnection failed')
    require(f.stat().st_size==sizes[region],'Wrong size')
    arc['idle'](directory,kit)
    digest=sha256(f.read_bytes()).hexdigest()
    f.rename(dest)
    (directory/(region+'.sha256')).write_text(digest+'\n')
    print(region, digest,flush=True)
    return dest


def boot_idle():
    profile['verify_kit']()
    serial=profile['SERIAL']
    def devices():
        return sp.check_output(['fastboot','devices'],text=True,timeout=5).split()
    require(devices()==[serial,'fastboot'],'Unexpected stock fastboot')
    require('product: cepheus' in sp.check_output(['fastboot','-s',serial,'getvar','product'],
            text=True,stderr=sp.STDOUT,timeout=5).splitlines(),'Not cepheus')
    sp.run(['fastboot','-s',serial,'boot',kit/profile['IMAGE']],check=True,timeout=30)
    for _ in range(40):
        if devices()==['xnuloader','fastboot']:
            return
        time.sleep(1)
    raise RuntimeError('No RX2')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    p.add_argument('regions',nargs='+',choices=sizes)
    p.add_argument('--stock',action='store_true')
    a=p.parse_args()
    os.umask(0o077)
    if a.stock:
        boot_idle()
    for region in a.regions:
        read(a.folder,region)
