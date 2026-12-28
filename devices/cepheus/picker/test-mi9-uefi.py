#!/usr/bin/env python3
"""Exercise the packaged AArch64 picker, framebuffer writes and both handoffs in Unicorn."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from PIL import Image
import unicorn as uc
from unicorn import arm64_const as arm

if not __debug__:
    raise RuntimeError('Run tests with Python assertions enabled')

here = Path(__file__).resolve().parent
kit = runpy.run_path(str(here / 'mi9-dual.py'))
model = runpy.run_path(str(here / 'test-mi9-uefi-keys.py'))
ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument('root', type=Path, help='output directory of mi9-uefi.py')
ap.add_argument('--stock', required=True, type=Path)
ap.add_argument('--resident', required=True, type=Path)
ap.add_argument('--art-dir', type=Path, help='directory used for the optional local theme')
ap.add_argument('--dtb', type=Path, help='final Mi 9 ABL tree (default from resident image)')
ap.add_argument('--previews', action='store_true', help='save PNGs in the build directory')
args = ap.parse_args()
root = args.root
img = (root / 'boot.img').read_bytes()
m = json.loads((root / 'manifest.json').read_text())
assert m['boot'] == hashlib.sha256(img).hexdigest() and len(img) == m['bytes']
assert m['artwork'] == ('local' if args.art_dir else 'portable')
raw, trees = kit['unpack_gzip'](kit['kernel_of'](img))
stock, linux, orig, od, resident_sha = kit['inputs'](args.stock, args.resident)
assert m['stock'] == kit['digest'](stock) and resident_sha == m['resident']
assert trees == orig and raw[2<<20:(2<<20)+len(linux)] == linux
assert raw[0x3200000:0x3200000+len(od)] == od
assert struct.unpack_from('<4sIQQQ', raw, 64) == (b'OPCK', 1, 2<<20, 0x3200000, len(linux))
assert raw[56:60] == b'ARMd' and struct.unpack_from('<Q', raw, 16)[0] == len(raw)
kernel = kit['kernel_of'](img)
assert img[576:608] == hashlib.sha1(kernel + struct.pack('<4I', len(kernel), 0, 0, 0)).digest().ljust(32, b'\0')
assert img[12:576] == stock[12:576] and img[608:4096] == stock[608:4096]
if args.dtb:
    DTB = args.dtb.read_bytes()
else:
    entry = kit['kernel_of'](args.resident.read_bytes(), resident=True)
    _, DTB = kit['unpack_gzip'](entry)
assert 40 <= len(DTB) <= 8 << 20
base,dtb,fb=0x80080000,0x86000000,0x9c000000
size=1080*2340*4
hz=19200000
def run(name,seq=(),want=0,bad=False,fail=False,action=None):
    cpu=uc.Uc(uc.UC_ARCH_ARM64,uc.UC_MODE_ARM)
    cpu.mem_map(base,2<<20,uc.UC_PROT_READ|uc.UC_PROT_EXEC)
    cpu.mem_write(base,raw[:m['picker_bytes']])
    cpu.mem_protect(base+0x180000,0x80000,uc.UC_PROT_READ|uc.UC_PROT_WRITE)
    cpu.mem_map(dtb,(len(DTB)+4095)&~4095,uc.UC_PROT_READ)
    cpu.mem_write(dtb,DTB if not bad else b'BAD!')
    cpu.mem_map(fb,(size+4095)&~4095,uc.UC_PROT_READ|uc.UC_PROT_WRITE)
    cpu.mem_write(fb+size,b'canary')
    targets=(base+0x200000,base+0x3200000)
    for target in targets:
        cpu.mem_map(target,4096)
        cpu.hook_add(uc.UC_HOOK_CODE,lambda c,*a:c.emu_stop(),begin=target,end=target)
    regs=(arm.UC_ARM64_REG_X0,arm.UC_ARM64_REG_X1,arm.UC_ARM64_REG_X2,arm.UC_ARM64_REG_X3,arm.UC_ARM64_REG_SP)
    args=(dtb,0x1234,0x5678,0x9abcdef00,0x9f001000)
    for r,v in zip(regs,args):cpu.reg_write(r,v)
    count=0
    def held():
        nonlocal count
        index=count//2
        count+=1
        return seq[index] if index<len(seq) else 0
    keys=model['Keys'](cpu,held)
    if fail: keys.table[0x0c440000]=0
    now=0
    def counter(c,reg,cp,user):
        nonlocal now
        assert cp[:4]==(14,0,3,3) and cp.op2 in (0,2)
        now+=hz//1000
        c.reg_write(reg,hz if cp.op2==0 else now)
        return 1
    cpu.hook_add(uc.UC_HOOK_INSN,counter,aux1=arm.UC_ARM64_INS_MRS)
    actions=[]
    def smc(c,number,user):
        assert number==13 and action in (2,3),(number,action)
        fn=c.reg_read(arm.UC_ARM64_REG_X0)
        assert fn=={2:0x84000009,3:0x84000008}[action]
        actions.append(fn)
        check_display(Image.frombytes('RGB',(1080,2340),bytes(c.mem_read(fb,size)),'raw','BGRX'),action)
    cpu.hook_add(uc.UC_HOOK_INTR,smc)
    cpu.emu_start(base,0,timeout=14000000)
    assert len(actions)==int(action is not None),name
    pc=cpu.reg_read(arm.UC_ARM64_REG_PC)
    assert pc==targets[want],(name,hex(pc),count,now/hz)
    assert tuple(cpu.reg_read(r) for r in regs)==args
    assert cpu.mem_read(fb+size,6)==b'canary'
    if bad or fail:
        assert not keys.commands and not any(cpu.mem_read(fb,size))
    else:
        assert count>4,(name,count)
        pixels=Image.frombytes('RGB',(1080,2340),bytes(cpu.mem_read(fb,size)),'raw','BGRX')
        if not actions:
            check_display(pixels,want)
    print('PASS',name,'PSCI' if actions else ('Darwin' if want else 'Android'),round(now/hz,3),flush=True)


art = runpy.run_path(str(here / 'mi9-uefi-art.py'))
corner, arrow, controls, robot, icon = (art['local_art'](args.art_dir) if args.art_dir
                                       else art['portable_art']())
screens = {}


def check_display(pixels, focus):
    if focus in screens:
        assert screens[focus] == pixels.tobytes()
        return
    screens[focus] = pixels.tobytes()
    if args.previews:
        pixels.save(root / f'menu-{focus}.png')
    assert pixels.getbbox()[0] >= 239 and pixels.getbbox()[2] <= 841
    assert not pixels.crop((0, 0, 1080, 1005)).getbbox()
    assert not pixels.crop((0, 1426, 1080, 2166)).getbbox()
    assert not pixels.crop((0, 2262, 1080, 2340)).getbbox()

    def exact(src, x, y):
        assert src.tobytes() == pixels.crop((x, y, x + src.width, y + src.height)).tobytes()

    for i, x in enumerate((239, 553)):
        assert pixels.getpixel((x+25, 1030)) == ((128,)*3 if i == focus else (0,)*3)
        assert pixels.crop((x, 1302, x+288, 1334)).getbbox()
        if i == focus:
            exact(arrow, x+96, 1330)
            exact(corner, x, 1005)
        else:
            assert not pixels.crop((x+96, 1330, x+192, 1426)).getbbox()
    if args.art_dir:
        for x, y in [(144,151), (103,185), (182,200)]:
            src = robot.getpixel((round((x-23)*1.25+.25), round((y-71)*1.25+.25)))
            dst = pixels.getpixel((239+x, 1005+y))
            assert src[3] == 255 and dst[1] > dst[0] and all(abs(a-b) <= 4 for a,b in zip(src,dst))
        for u, v in [(95,76), (80,105), (120,60), (103,138)]:
            src = icon.getpixel((u,v))
            dst = pixels.getpixel((553+54+2*(u-51), 1005+34+2*(v-35)))
            assert all(abs(a-b) <= 4 for a,b in zip(src,dst))
    else:
        assert pixels.getpixel((239+144, 1005+150)) == (70, 218, 129)
        assert pixels.getpixel((553+144, 1005+90)) == icon.getpixel((96,63))[:3]
    for x, y in [(40,140), (140,30), (140,260), (241,150)]:
        assert pixels.getpixel((553+x, 1005+y)) == ((128,)*3 if focus == 1 else (0,)*3)
    if focus < 2:
        exact(controls, 406, 2166)
    else:
        assert pixels.getpixel((426+172*(focus-2), 2186)) == (128,)*3


release=[0]*4
power=[1]*3
down=[4]*4+release
up=[2]*4+release
run('wrong-tree',bad=True)
run('no-pmic',fail=True)
run('timeout')
run('power-on-held',[1]*8+release+down+power,1)
run('down-ios',release+down+power,1)
run('down-during-paint',[0]+down+power,1)
run('held-up-on-entry',up+power)
run('held-down-on-entry',down+power)
run('up-previous-ios',release+up*3+power,1)
run('down-up',release+down+up+power)
run('up-down',release+up+down+power)
run('bounce',release+[4]+release+power)
run('no-confirm',release+down)
run('hold-down',release+[4]*12+release+power,1)
run('hold-up',release+[2]*12+release+power+release,action=3)
run('up-restart',release+up*2+power+release,action=2)
run('down-off',release+down*3+power+release,action=3)
run('up-off',release+up+power+release,action=3)
run('down-restart',release+down*2+power+release,action=2)
run('down-wrap',release+down*4+power)
run('up-wrap',release+up*4+power)
run('power-chord',release+up+[3]*4+release)
run('cancel-power',release+up+power+[3]*3+release)
assert set(screens)==set(range(4))
