#!/usr/bin/env python3
"""Check the Mi 9 ABL tree parser with synthetic or local firmware trees."""
import argparse
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SPLASH = '/reserved-memory/cont_splash_region'
SPMI = '/soc/qcom,spmi@c440000'

# Input cases are exact-sized mallocs. ASan traps any read beyond them.
DRIVER = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mi9-uefi-fdt.h"

int main(void) {
    if (mi9_tree_ok(NULL)) return 1;
    unsigned n, want;
    while (scanf("%u %u", &n, &want) == 2) {
        if (getchar() != '\n') return 2;
        uint8_t *p = malloc(n), *save = malloc(n);
        if (!p || !save || fread(p, 1, n, stdin) != n) return 3;
        memcpy(save, p, n);
        if (mi9_tree_ok(p + 1) || mi9_tree_ok(p + 4)) return 4;
        if (mi9_tree_ok(p) != (int)want || memcmp(p, save, n)) return 5;
        free(save);
        free(p);
        puts("ok");
    }
    return 0;
}
'''


def cells(*n):
    return struct.pack('>' + len(n) * 'I', *n)


def change(t, at, n):
    return t[:at] + cells(n) + t[at + 4:]


def index(t):
    """Locate properties by their actual paths, including identical names in other nodes."""
    _, total, pos, strings, *rest = struct.unpack_from('>10I', t)
    assert total == len(t)
    path, fields = [], {}
    while pos < strings:
        token, = struct.unpack_from('>I', t, pos)
        pos += 4
        if token == 1:
            stop = t.index(0, pos)
            path.append(t[pos:stop].decode())
            pos = (stop + 4) & ~3
        elif token == 2:
            path.pop()
        elif token == 3:
            length, name = struct.unpack_from('>II', t, pos)
            name += strings
            field = t[name:t.index(0, name)].decode()
            fields['/'.join(path) + '/' + field] = (pos - 4, t[pos + 8:pos + 8 + length])
            pos += 8 + ((length + 3) & ~3)
        elif token == 9:
            break
        else:
            assert token == 4
    return fields


def splice(t, at, n, fragment):
    """Adjust the three block lengths when replacing a token in a test copy."""
    data = bytearray(t[:at] + fragment + t[at + n:])
    for off in (4, 12, 36):
        old, = struct.unpack_from('>I', t, off)
        struct.pack_into('>I', data, off, old + len(fragment) - n)
    return bytes(data)


def prop(t, fields, path, value):
    pos, old = fields[path]
    replacement = b''
    if value is not None:
        replacement = cells(3, len(value)) + t[pos + 8:pos + 12] + value + bytes(-len(value) % 4)
    return splice(t, pos, 12 + ((len(old) + 3) & ~3), replacement)


def synthetic(unit=False, phandle=0x583):
    """Minimal FDT v17. Supply only the fields read by mi9_tree_ok()."""
    strings = bytearray()

    def padded(data):
        return data + bytes(-len(data) % 4)

    def node(name, props, *children):
        body = cells(1) + padded(name.encode() + b'\0')
        for field, value in props.items():
            body += cells(3, len(value), len(strings)) + padded(value)
            strings.extend(field.encode() + b'\0')
        return body + b''.join(children) + cells(2)

    counts = {'#address-cells': cells(2), '#size-cells': cells(2)}
    root = {'model': b'CEPHEUS\0', 'qcom,msm-id': cells(0x153, 0x20000),
            'qcom,board-id': cells(0x25, 0), **counts}
    chosen = node('chosen', {'bootargs': b'androidboot.hardware=qcom\0'})
    splash = node('cont_splash_region' + ('@9c000000' if unit else ''),
                  {'reg': cells(0, 0x9c000000, 0, 0x02400000)})
    reserved = node('reserved-memory', {**counts, 'ranges': b''}, splash)
    keys = node('gpio_keys', {}, node('vol_up', {'gpios': cells(phandle, 6, 1)}))
    pmic = node('qcom,pm8150@0', {},
                node('pinctrl@c000', {'phandle': cells(phandle)}),
                node('qcom,power-on@800', {'reg': cells(0x800, 0x100)}))
    regs = cells(0xc440000, 0, 0xc600000, 0, 0xe600000, 0, 0xe700000, 0, 0xc40a000, 0)
    bus = node('qcom,spmi@c440000', {'reg': regs}, pmic)
    data = node('', root, chosen, reserved, node('soc', {}, keys, bus)) + cells(9)
    at = 56 + len(data)
    return cells(0xd00dfeed, at + len(strings), 56, at, 40, 17, 16, 0,
                 len(strings), len(data)) + bytes(16) + data + bytes(strings)


def cases(args):
    if args.firmware:
        f = args.firmware.read_bytes()
        m = index(f)
        yield 'captured firmware', f, 1
        yield 'recovery @9c000000', args.recovery.read_bytes(), 1
        for i in range(5):
            yield f'unpatched tree {i}', (args.stock_dir / f'boot-{i:02}.dtb').read_bytes(), 0

        # The offline fdtoverlay merge has the SoC root and no ABL arguments.
        # Model the extra root properties, RAM map and bootargs ABL supplies.
        # This fixture is illustrative, distinct from the captured DTBs above.
        stock = (args.stock_dir / 'cepheus-v2.dtb').read_bytes()
        overlay = index((args.stock_dir / 'dtbo-06.dtb').read_bytes())
        yield 'pre-ABL merge', stock, 0
        fields = index(stock)
        for path in sorted(['/model', '/compatible', '/qcom,board-id', '/chosen/bootargs', '/memory/reg'],
                           key=lambda k: fields[k][0], reverse=True):
            source = overlay if path.count('/') == 1 else m
            stock = prop(stock, fields, path, source[path][1])
        yield 'stock merge with ABL fields', stock, 1
    else:
        f, stock = synthetic(), synthetic(unit=True, phandle=7)
        m = index(f)
        yield 'synthetic firmware', f, 1
        yield 'alternate phandle and splash name', stock, 1
        for phandle in (0, 1, 0x583, 0x584, 0xffffffff):
            yield f'phandle {phandle}', synthetic(phandle=phandle), int(0 < phandle < 0xffffffff)
        yield 'disabled PMIC', f.replace(b'qcom,pm8150@0', b'qcom,pm8150@1'), 0
        yield 'missing reserved memory', f.replace(b'reserved-memory', b'reserved_memorY'), 0
    cmd = '/chosen/bootargs'
    normal = b'androidboot.hardware=qcom'
    for title, value in [
        ('short normal', normal + b' androidboot.mode=normal\0'),
        ('absent', None), ('empty', b'\0'), ('no android arguments', b'quiet\0'),
        ('missing terminator', normal), ('prefix collision', normal + b'2\0'),
        ('off charger', normal + b' androidboot.mode=charger\0'),
        ('quoted charger', b'androidboot.mode="charger" ' + normal + b'\0'),
        ('after terminator', normal + b'\0androidboot.mode=charger\0'),
        ('conflicting mode', normal + b' androidboot.mode=normal androidboot.mode=charger\0'),
    ]:
        yield title, prop(f, m, cmd, value), int(title == 'short normal')
    for path, value in [
        ('/model', b'cepheus\0'), ('/model', b'CEPHEUS\0more\0'),
        ('/model', b'CEPHEUS!'), ('/model', None),
        ('/qcom,board-id', cells(0, 0)), ('/qcom,msm-id', cells(0x169, 0x20000)),
        ('/#address-cells', cells(1)), ('/reserved-memory/#size-cells', cells(1)),
        ('/reserved-memory/ranges', cells(1)), (SPLASH + '/reg', None),
        (SPLASH + '/reg', cells(0, 0x9c000000, 0, 4320 * 2340 - 1)),
        (SPLASH + '/reg', cells(0, 0x9c001000, 0, 0x02400000)),
        (SPLASH + '/reg', cells(1, 0x9c000000, 0, 0x02400000)),
        (SPMI + '/reg', bytes(40)), (SPMI + '/qcom,pm8150@0/qcom,power-on@800/reg', cells(0, 0)),
        ('/soc/gpio_keys/vol_up/gpios', cells(0x583, 5, 1)),
        ('/soc/gpio_keys/vol_up/gpios', cells(0x584, 6, 1)),
    ]:
        yield path, prop(f, m, path, value), 0
    pos = m['/model'][0]
    yield 'duplicate root model', splice(f, pos, 0, f[pos:pos + 20]), 0
    yield 'valid NOP', splice(f, pos, 0, cells(4)), 1
    yield 'wrong chosen', f.replace(b'\x00\x00\x00\x01chosen\0', cells(1) + b'chosenX'), 0
    yield 'wrong splash unit', stock.replace(b'cont_splash_region@9c000000', b'cont_splash_region@98000000'), 0
    yield 'unterminated strings', f[:-1] + b'x', 0
    for off, value in [(0, 0), (4, 32), (4, len(f) - 1), (4, 0xffffffff), (8, 57),
                       (12, 56), (16, 48), (20, 16), (32, 0xffffffff), (36, 0xffffffff),
                       (pos, 2), (pos + 4, 0xffffffff), (pos + 8, 0xffffffff),
                       (struct.unpack_from('>I', f, 12)[0] - 4, 0)]:
        yield f'bad word at {off}', change(f, off, value), 0


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('Run tests with Python assertions enabled')
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--firmware', type=Path, help='local final ABL tree')
    ap.add_argument('--recovery', type=Path, help='local recovery tree')
    ap.add_argument('--stock-dir', type=Path, help='local DTB fixtures')
    args = ap.parse_args()
    if any(vars(args).values()) and not all(vars(args).values()):
        ap.error('Supply all three fixture paths together or omit them for synthetic data')
    with tempfile.TemporaryDirectory() as work:
        exe = Path(work) / 'test'
        flags = ['clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', HERE]
        subprocess.run(flags + ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                '-x', 'c', '-', '-o', exe], input=DRIVER.encode(), check=True)
        fixtures = list(cases(args))
        request = b''.join(f'{len(data)} {expected}\n'.encode() + data
                           for _, data, expected in fixtures)
        result = subprocess.run([exe], input=request, stdout=subprocess.PIPE)
        done = result.stdout.count(b'ok\n')
        if result.returncode or done != len(fixtures):
            name = fixtures[done][0] if done < len(fixtures) else 'driver exit'
            raise RuntimeError(f'{name} failed ({result.returncode})')
        print(f'PASS {done} tree cases (ASan + UBSan)')
