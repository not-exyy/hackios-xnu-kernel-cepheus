#!/usr/bin/env python3
"""Check physical readbacks from resident-snapshot.py, never issue a write."""
import argparse,runpy,json
from pathlib import Path
from hashlib import sha256
tr=runpy.run_path(str(Path(__file__).with_name('resident-transfer.py')))
check,digest=tr['check'],tr['digest']

def verify(pack,folder,mode):
    data,info=tr['validate'](pack)
    before=pack.parent/'before'
    report={}
    for name in ('window','recovery','boot','gpt-current'):
        if name=='boot' and mode=='before-flash':
            continue
        if name=='window' and mode=='recovery-only':
            continue
        f=folder/(name+'.bin')
        got=f.read_bytes()
        expected=(before/f.name).read_bytes()
        if name=='window':
            check(expected==bytes(len(expected)),'Initial window not empty')
            expected=expected[:4096]+data+expected[4096+len(data):]
            report['resident_bytes']=len(data)
            report['resident_sha256']=sha256(got[4096:4096+len(data)]).hexdigest()
        if name=='recovery' and mode!='before-flash':
            img=(pack/'recovery.img').read_bytes()
            check(len(got)==len(expected) and got.startswith(img),'Recovery does not start with the resident image')
            report['image_sha256']=sha256(got[:len(img)]).hexdigest()
            check(got[len(img):]==expected[len(img):],'Recovery changed beyond the image')
            report['unused_recovery_tail_matches_original']=True
        else:
            check(got==expected,name+' mismatch')
        report[name]=sha256(got).hexdigest()
    check(report['gpt-current']==info['gpt_sha256'],'Wrong GPT')
    result=json.dumps(report,indent=2)
    print(result)
    (folder/'comparison.json').write_text(result+'\n')

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('pack',type=Path)
    p.add_argument('folder',type=Path)
    p.add_argument('mode',choices=('before-flash','recovery-only','final'))
    a=p.parse_args()
    verify(a.pack,a.folder,a.mode)
