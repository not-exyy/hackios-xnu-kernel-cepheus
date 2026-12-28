"""Read-only, verified snapshots of the Mi 9 archive slots from idle RX2."""
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import time

V = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'ufs_var.py'))


def require(ok, message):
    if not ok:
        raise ValueError(message)


def rx(*args):
    p = subprocess.run(['fastboot', '-s', 'xnuloader', *args], capture_output=True, timeout=30)
    text = (p.stdout + p.stderr).decode(errors='replace')
    require(not p.returncode and 'FAILED' not in text, text)
    return text


def idle(folder, kit):
    require(subprocess.check_output(['fastboot', 'devices'], text=True, timeout=5).split()
            == ['xnuloader', 'fastboot'], 'Expected the Mi 9 RX2 alone')
    for key, expect in [('board', 'cepheus'), ('usb', 'rx2 '), ('result', 'idle')]:
        require(any(line.startswith(key + ': ' + expect) for line in rx('getvar', key).splitlines()), key)
    data = read(folder, ('gpt', '0'), (kit / 'gpt-install.bin').stat().st_size)
    require(sha256(data).hexdigest() == V['GPT_SHA256'] and data == (kit / 'gpt-install.bin').read_bytes(),
            'Unexpected device GPT')
    (folder / 'gpt-current.bin').write_bytes(data)


def read(folder, request, size):
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        dest = Path(tmp) / 'block'
        for attempt in range(6):
            try:
                rx('oem', *request)
                rx('get_staged', str(dest))
                data = dest.read_bytes()
                require(len(data) == size, 'Short UFS read')
                return data
            except ValueError as exc:
                if 'usb_read failed' not in str(exc) or attempt == 5:
                    raise
                time.sleep(.2)


def read_at(folder, offset, size):
    return read(folder, ('darwin-read', '0', f'{offset:x}', f'{size:x}'), size)


def build_tool(name, dest):
    flags = []
    if name == 'rx2-archive-read':
        require(V['GPT_SHA256'], 'Set CEPHEUS_UFS_PROFILE')
        flags.append('-DCEPHEUS_GPT_SHA256="' + V['GPT_SHA256'] + '"')
    subprocess.run(['xcrun','clang','-O2','-std=c11',*flags,Path(__file__).with_name(name+'.c'),
                    '-framework','IOKit','-framework','CoreFoundation','-lz','-o',dest],check=True)


def transfer(folder, kit, index, temporary):
    """Retry only a failed read from an idle, identified RX2 at the same port."""
    with tempfile.TemporaryDirectory() as work:
        readbin, usb = Path(work)/'reader', Path(work)/'usb'
        build_tool('rx2-archive-read',readbin)
        build_tool('rx2-camera-usb',usb)
        def identity():
            return subprocess.check_output([usb],text=True,timeout=4).strip()
        port = identity().split(':')[1]
        for attempt in range(81):
            p = subprocess.run([readbin,str(index),temporary],capture_output=True,text=True,timeout=240)
            with (folder/'usb-read.log').open('a') as log:
                log.write(p.stderr)
            if not p.returncode:
                return
            reason = p.stderr.strip().splitlines()[-1]
            require('failed at ' in reason and '(0xe00002ed)' in reason and attempt < 80, reason)
            old = identity()
            require(old.split(':')[1]==port, 'USB port changed')
            subprocess.run([usb,'--recover',old],check=True,timeout=8)
            time.sleep(1.6)
            new = identity()
            require(new!=old and new.split(':')[1]==port,'RX2 did not reconnect')
            # The reader authenticates board, idle state and GPT on each open.


def snapshot(folder, kit, previous=None):
    """Read both slots, verify CRCs and guard blocks. Resume only a matching partial."""
    folder.mkdir(mode=0o700,parents=True,exist_ok=True)
    require(not folder.is_symlink() and folder.stat().st_mode & 0o077 == 0,'Private backup required')
    require(not (folder/'slots.json').exists(), 'Backup already completed')
    idle(folder,kit)
    block, stride, first=V['BLOCK'], V['SLOT_BYTES'], V['FIRST']
    headers=[read_at(folder,first+i*stride,block) for i in range(2)]
    files=[folder/f'archive-{i}.partial' for i in range(2)]
    for i,path in enumerate(files):
        require(not path.with_suffix('.bin').exists() and not path.is_symlink(),'Use fresh backup paths')
        transfer(folder,kit,i,path)
    def fetch(offset,size):
        i,rel=divmod(offset-first,stride)
        with files[i].open('rb') as f:
            f.seek(rel)
            return f.read(size)
    result=V['audit_slots'](fetch)
    for i,row in enumerate(result):
        offset=first+i*stride
        require(read_at(folder,offset,block)==headers[i]==fetch(offset,block),'Changed header')
        digest=sha256()
        with files[i].open('rb') as f:
            for chunk in iter(lambda:f.read(2<<20),b''):
                digest.update(chunk)
        row['sha256']=digest.hexdigest()
        if previous:
            with (previous/f'archive-{i}.bin').open('rb') as f:
                if f.read(block)==headers[i]:
                    old=json.loads((previous/'slots.json').read_text())[i]
                    require(row==old,'Unchanged header with different payload')
    for name,pos in [('system',0),('before',first-block),('after',V['END'])]:
        content=read_at(folder,pos,block)
        if previous:
            require(content==(previous/(name+'.bin')).read_bytes(),'Guard block differs')
        (folder/(name+'.bin')).write_bytes(content)
    for path in files:
        path.rename(path.with_suffix('.bin'))
    (folder/'slots.json').write_text(json.dumps(result,indent=2)+'\n')
    return result


if __name__=='__main__':
    import argparse
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('--previous',type=Path)
    a=parser.parse_args()
    base=Path(__file__).resolve().parents[3]/'build/cepheus-nabu'
    os.umask(0o077)
    print(snapshot(a.folder,base/'a640-camera-longmic3-live-ro-kit-20261228',a.previous))
