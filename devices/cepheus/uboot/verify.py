#!/usr/bin/env python3
"""Verify pinned files, diagnostic config and the actual appended FDT without hardware."""
from argparse import ArgumentParser
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

root = Path(__file__).resolve().parent
parser = ArgumentParser(description=__doc__)
parser.add_argument('out', nargs='?', default=root/'out', type=Path)
parser.add_argument('--profile', type=Path,
                    default=root/('ubuntu-24.04.json' if sys.platform.startswith('linux') else 'baseline.json'))
args = parser.parse_args()
out = args.out.resolve()
profile = json.loads(args.profile.read_text())
m = profile.get('baseline', profile)
for name, info in m.items():
    data = (out/name).read_bytes()
    assert len(data) == info['bytes'] and hashlib.sha256(data).hexdigest() == info['sha256'], name
binary = (out/'u-boot.bin').read_bytes()
dtb = (out/'u-boot.dtb').read_bytes()
assert binary.endswith(dtb) and binary[56:60]==b'ARM\x64'
assert hashlib.sha256(dtb).hexdigest()=='61271bcdd271dae178bb24f81ebd2339a0bba6ef7c1a9bd9c7d29541e35f6841'
cfg = (out/'.config').read_text().splitlines()
for name in ('EFI_VARIABLE_NO_STORE','ENV_IS_NOWHERE','SCSI','UFS','UFS_QCOM','EFI_LOADER','EFI_QCOM_USB_DEVICE','USB_DWC3_GADGET','OF_SEPARATE','CMD_HAKIOS'):
    assert 'CONFIG_'+name+'=y' in cfg, name
for name in ('EFI_VARIABLE_FILE_STORE','FASTBOOT_FLASH','SYS_64BIT_LBA'):
    assert '# CONFIG_'+name+' is not set' in cfg, name

def prop(node, key, fmt='s'):
    return subprocess.check_output(['fdtget','-t',fmt,str(out/'u-boot.dtb'),node,key],text=True).strip()

assert prop('/','compatible')=='xiaomi,cepheus qcom,sm8150'
assert prop('/cpus/cpu@700','enable-method')=='psci' and prop('/cpus/cpu@700','reg','x')=='0 700'
assert prop('/psci','method')=='smc' and prop('/psci','compatible')=='arm,psci-1.0'
assert prop('/soc@0/ufshc@1d84000','status')=='okay' and 'qcom,sm8150-ufshc' in prop('/soc@0/ufshc@1d84000','compatible')
assert prop('/soc@0/usb@a6f8800','status')=='okay'
assert prop('/soc@0/usb@a6f8800/usb@a600000','dr_mode')=='peripheral'
assert prop('/reserved-memory','#address-cells','x')==prop('/reserved-memory','#size-cells','x')=='2'
children=subprocess.check_output(['fdtget','-l',str(out/'u-boot.dtb'),'/reserved-memory'],text=True).split()
ranges=[]
for child in children:
    cells=[int(x,16) for x in prop('/reserved-memory/'+child,'reg','x').split()]
    assert len(cells)%4 == 0
    for i in range(0,len(cells),4):
        addr=(cells[i]<<32)|cells[i+1]
        size=(cells[i+2]<<32)|cells[i+3]
        ranges.append((addr,size))
pos,=struct.unpack_from('>I',dtb,16)
while True:
    a,s=struct.unpack_from('>QQ',dtb,pos)
    if a==s==0: break
    ranges.append((a,s))
    pos+=16
assert all(a+s<=0xf0000000 or a>=0xf4000000 for a,s in ranges)
print(f'PASS: {len(m)} file hashes; appended control FDT; {len(ranges)} reservation ranges; SCSI/UFS, USB gadget, PSCI and read-only config')
