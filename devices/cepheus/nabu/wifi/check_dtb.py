"""Check the prerequisite SM8150 device-tree cells before considering SNOC/WLFW."""
import struct
import sys
from pathlib import Path


def tree(blob):
    magic, size, pos, names, _, _, _, _, nlen, slen = struct.unpack_from('>10I', blob)
    if magic != 0xd00dfeed or max(pos+slen, names+nlen) > size or size > len(blob):
        raise ValueError('bad FDT header')
    data = blob[pos:pos+slen]
    strings = blob[names:names+nlen]
    stack, nodes = [], {}
    pos = 0
    while True:
        tag, = struct.unpack_from('>I', data, pos)
        pos += 4
        if tag == 1:
            end = data.index(0, pos)
            stack.append(data[pos:end].decode())
            pos = (end+4) & ~3
            nodes['/'.join(stack)] = {}
        elif tag == 2:
            stack.pop()
        elif tag == 3:
            length, offset = struct.unpack_from('>II', data, pos)
            key = strings[offset:strings.index(0, offset)].decode()
            pos += 8
            nodes['/'.join(stack)][key] = data[pos:pos+length]
            pos += (length+3) & ~3
        elif tag == 9 and not stack:
            return nodes
        elif tag != 4:
            raise ValueError('bad FDT structure')


def check(blob):
    nodes = tree(blob)
    wlan = '/soc/qcom,icnss@18800000'
    msa = '/reserved-memory/pil_wlan_fw_region'
    def expect(path, key, *values):
        if nodes[path][key] != struct.pack('>%dI' % len(values), *values):
            raise ValueError(f'{path} {key} mismatch')
    expect('/reserved-memory/smem', 'reg', 0, 0x86000000, 0, 0x200000)
    expect('/reserved-memory/modem_region', 'reg', 0, 0x8e000000, 0, 0x9600000)
    expect('/soc/qcom,smp2p-modem@1799000c', 'qcom,smem', 435, 428)
    expect(msa, 'reg', 0, 0x8bc00000, 0, 0x180000)
    expect(wlan, 'qcom,wlan-msa-fixed-region', *struct.unpack('>I', nodes[msa]['phandle']))
    expect(wlan, 'qcom,wlan-msa-memory', 0x100000)
    expect(wlan, 'reg', 0x18800000, 0x800000, 0xa0000000, 0x10000000, 0xb0000000, 0x10000)
    if struct.unpack('>III', nodes[wlan]['iommus'])[1:] != (0x640, 1):
        raise ValueError('SNOC SID/mask mismatch')


if __name__ == '__main__':
    check(Path(sys.argv[1]).read_bytes())
    print('Cepheus SMEM, MPSS, SMP2P, ICNSS, MSA and SID/mask match the expected DT layout')
