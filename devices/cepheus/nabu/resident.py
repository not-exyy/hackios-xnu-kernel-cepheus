#!/usr/bin/env python3
"""Build a Mi 9 recovery entry and pinned UFS bundle. No USB or device operations."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import struct
import tempfile

HERE=Path(__file__).resolve().parent
cam=runpy.run_path(str(HERE/'gallery-camera.py'))
builder=runpy.run_path(str(HERE/'build-venus-loader.py'))
require=cam['require']
KIT,TOOLS=cam['KIT'],cam['TOOLS']
KERNEL='cc809055f5f3301538f8567821f4ffde439b30a9a209e2df08f71e558fb487cd'
CLOCK='1033942ff5ff25f54de42a838dd18524d071adc0902342c8e000964a8bad23e0'
BLOCK=4096
FIRST=2042368
LIMIT=2075136


def padded(blob):
    return blob+bytes(-len(blob)%BLOCK)


def make_bundle(flash,xnup,image):
    require(len(flash)%BLOCK==0 and sha256(flash).hexdigest()==cam['boot']['CAMERA_BOOTSTRAP'],
            'Unexpected flashboot')
    require(xnup[:4]==b'XNUP' and struct.unpack_from('<I',xnup,4)[0]==len(xnup)-8,'Invalid XNUP')
    require(image.startswith(b'ANDROID!') and len(image)<64<<20,'Invalid Recovery')
    header=struct.pack('<8sQQ32s32s',b'MI9UFS01',len(flash),len(xnup),
                       sha256(flash).digest(),sha256(xnup).digest())
    data=padded(header)+flash+padded(xnup)+padded(image)
    require(len(data)<=(LIMIT-FIRST)*BLOCK,'Bundle too large')
    runpy.run_path(str(HERE/'resident-install.py'))['validate'](data)
    return data


def prepare(folder,inputs):
    cam['verify_kit']()
    kernel=builder['pin'](inputs/'kernel.macho',KERNEL)
    clock=builder['pin'](inputs/'resident-clock',CLOCK)
    saver=builder['pin'](TOOLS/'camera-store',cam['SAVER'])
    root=cam['root']
    entries=root['read_root'](KIT/'root.apfs')
    rc=entries['/etc/rc']
    c=cam['camera']
    require(rc.data==c['BASE']+c['EXEC'],'Unknown launch jobs')
    startup=(b'/hakios/bin/resident-clock\n'+c['BASE']+
             b'/hakios/bin/camera-store watch &\n'+c['EXEC'])
    entries['/etc/rc']=rc._replace(data=startup)
    for name,value in [('camera-store',saver),('resident-clock',clock)]:
        entries['/bin/'+name]=root['Entry'](0o100755,0,0,value)
    with tempfile.TemporaryDirectory() as work:
        root['write_root'](entries,Path(work),folder/'root.apfs')
    require(root['read_root'](folder/'root.apfs')==entries,'Bad RAM root')
    (folder/'rc').write_bytes(startup)
    args=(KIT/'bootargs.txt').read_text().split()
    for key in ('software_watchdog=0','cpufreq=0','ddr=0','sensors=0'):
        args.remove(key)
    args[args.index('ufs_write=0')]='ufs_write=1'
    args+=['var_save_ms=200000','keep_words=store,resident','gallery=1']
    # RX2 binds gallery to the inactive slot in RAM. The PMIC sets the calendar.
    cmdline='loader_return_after=0 '+' '.join(args)
    require(len(cmdline.encode())+124<=1023 and len(set(a.partition('=')[0] for a in args))==len(args),
            'Boot arguments do not fit or repeat')
    (folder/'bootargs.txt').write_text(cmdline+'\n')
    def item(name,blob):
        return struct.pack('<16sII',name.encode(),len(blob),0)+blob+bytes(-len(blob)%16)
    body=(item('kernel',kernel)+item('ramdisk',(folder/'root.apfs').read_bytes())+
          item('identity',(KIT/'identity.bin').read_bytes())+item('platform',(KIT/'platform.bin').read_bytes())+
          item('cmdline',cmdline.encode()+b'\0')+bytes(24))
    xnup=struct.pack('<4sI',b'XNUP',len(body))+body
    (folder/'run.xnup').write_bytes(xnup)
    return (KIT/'flashboot.apfs').read_bytes(),xnup


def build(folder,inputs,zig):
    folder.mkdir(mode=0o700,parents=True,exist_ok=False)
    flash,xnup=prepare(folder,inputs)
    def compile_image(name,**kwargs):
        with tempfile.TemporaryDirectory() as tmp:
            image,report=builder['build'](Path(tmp),zig,False,**kwargs)
        (folder/(name+'.img')).write_bytes(image)
        (folder/(name+'.json')).write_text(json.dumps(report,indent=2,sort_keys=True)+'\n')
        return image
    recovery=compile_image('recovery',resident=(flash,xnup))
    data=make_bundle(flash,xnup,recovery)
    (folder/'bundle.bin').write_bytes(data)
    installer=compile_image('installer',install=data)
    require(installer!=recovery,'Two independent profiles required')
    details=dict(kernel=KERNEL,clock=CLOCK,first=FIRST,limit=FIRST+len(data)//BLOCK,
                 window_limit=2091520,flashboot_bytes=len(flash),xnup_bytes=len(xnup),
                 files={p.name:cam['digest'](p) for p in sorted(folder.iterdir()) if p.is_file()})
    (folder/'manifest.json').write_text(json.dumps(details,indent=2)+'\n')
    print(details)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('out',type=Path)
    p.add_argument('inputs',type=Path)
    p.add_argument('--zig',type=Path,default=TOOLS/'zig')
    a=p.parse_args()
    os.umask(0o077)
    build(a.out.resolve(),a.inputs.resolve(),a.zig.resolve(strict=True))
