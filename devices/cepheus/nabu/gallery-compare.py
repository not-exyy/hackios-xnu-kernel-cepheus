#!/usr/bin/env python3
"""Compare independently re-read UFS snapshots without unpacking private files."""
from hashlib import sha256
import argparse
import json
import mmap
from pathlib import Path
import runpy
import struct

HERE=Path(__file__).resolve().parent
proof=runpy.run_path(str(HERE/'camera-gallery-proof.py'))
require=runpy.run_path(str(HERE/'gallery-archive.py'))['require']


def unaffected(path, row):
    with path.open('rb') as f, mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as data:
        info,_=proof['slot'](data)
        require(sha256(data).hexdigest()==row['sha256'] and
                all(row[k]==v for k,v in info.items()),'Archive digest differs')
        pos=proof['BLOCK']
        digest=sha256()
        count=size=0
        for _ in range(info['entries']):
            start=pos
            _,_,_,_,_,length,attrs,_,_,n=proof['ENTRY'].unpack_from(data,pos)
            pos+=proof['ENTRY'].size
            name=data[pos:pos+length]
            pos+=length
            for _ in range(attrs):
                k,v=struct.unpack_from('<II',data,pos)
                pos+=8+k+v
            pos=(pos+n+7)&~7
            if any(name==root or name.startswith(root+b'/') for root in
                   (b'mobile/Media/DCIM', b'mobile/Media/PhotoData')):
                continue
            digest.update(memoryview(data)[start:pos])
            count+=1
            size+=pos-start
        return dict(entries=count,bytes=size,sha256=digest.hexdigest())


def compare(before,after):
    old,new=[json.loads((d/'slots.json').read_text()) for d in (before,after)]
    active=max(range(2),key=lambda j:old[j].get('generation',0))
    dest=1-active
    require(old[active]==new[active] and new[dest]['generation']==old[active]['generation']+1,
            'Wrong slot or generation')
    guards={}
    for name in ('gpt-current.bin','system.bin','before.bin','after.bin'):
        a,b=[(d/name).read_bytes() for d in (before,after)]
        require(a==b,'Guard changed')
        guards[name]=sha256(a).hexdigest()
    a=unaffected(before/f'archive-{active}.bin',old[active])
    b=unaffected(after/f'archive-{dest}.bin',new[dest])
    require(a==b,'Unexpected changes outside the two Media trees')
    with (after/f'archive-{active}.bin').open('rb') as f:
        require(sha256_file(f)==old[active]['sha256'],'Previous generation changed')
    return dict(before=old,after=new,unchanged_guards=guards,unchanged_outside_dcim_and_photodata=a)


def sha256_file(f):
    digest=sha256()
    for chunk in iter(lambda:f.read(2<<20),b''):
        digest.update(chunk)
    return digest.hexdigest()


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('before',type=Path)
    p.add_argument('after',type=Path)
    print(json.dumps(compare(**vars(p.parse_args())),indent=2))
