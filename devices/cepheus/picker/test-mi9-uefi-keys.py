#!/usr/bin/env python3
"""Exercise the actual AArch64 key reader with Unicorn 2.1, pyelftools and clang.
The Keys(cpu, held) MMIO model is also usable by a full selector test.
"""
import io
from pathlib import Path
import subprocess

import unicorn as uc
from unicorn import arm64_const as arm

# Literal observer addresses and allowed command words, independent of the C code.
PON, GPIO6 = 0x0e607c80, 0x0e608300
ID, LEVEL, CONFIG = 0x08000041, 0x08000100, 0x08000407
PROBE = [(PON, ID), (GPIO6, ID)]
SAMPLE = [(PON, LEVEL), (GPIO6, CONFIG), (GPIO6, LEVEL)]


class Keys:
    """Mi 9 PM8150. held() returns bit 0 for power, 1 for Vol+, 2 for Vol-."""
    def __init__(self, cpu, held=lambda: 0):
        self.held = held
        self.table = {
            0x0c440000: 0x50000000, 0x0c440004: 512,
            0x0c440ce4: 0x01000800, 0x0c440d18: 0x0100c500,
            0x0c40aae4: 0, 0x0c40ab18: 0,
        }
        self.data = {(PON, ID): 0x0401, (GPIO6, ID): 0x1110,
                     (GPIO6, CONFIG): 0x0080000000000000}
        self.status = {}
        self.commands = []
        self.pending = self.polls = 0
        self.ready = False
        for base in (0x0c440000, 0x0c40a000, 0x0e607000, 0x0e608000):
            cpu.mmio_map(base, 4096, self._read, base, self._write, base)

    def _write(self, cpu, offset, size, value, base):
        request = (base + offset, value)
        assert size == 4 and request in PROBE + SAMPLE, request
        self.commands.append(request)
        self.ready = False
        self.polls = 0

    def _read(self, cpu, offset, size, base):
        addr = base + offset
        assert size == 4, hex(addr)
        if addr in self.table:
            return self.table[addr]
        request = self.commands[-1]
        reg = addr - request[0]
        if reg == 8:
            self.polls += 1
            if self.polls <= self.pending:
                return 0
            status = self.status.get(request, 1)
            self.ready = status & 15 == 1
            return status
        assert self.ready, 'read data from failed or incomplete transaction'
        if reg == 0x1c:
            assert request == (GPIO6, CONFIG)
            return self.data[request] >> 32
        assert reg == 0x18, hex(addr)
        if request in self.data:
            return self.data[request] & 0xffffffff
        keys = self.held()
        if request == (PON, LEVEL):
            return 4 | (keys & 1) | ((keys & 4) >> 1)
        assert request == (GPIO6, LEVEL)
        return int(not (keys & 2))


def compile_reader():
    from elftools.elf.elffile import ELFFile
    source = b"""
#include <stdint.h>
static uint64_t ticks(void) {
    uint64_t t;
    __asm__ volatile ("isb; mrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}
#include "mi9-uefi-keys.h"
int entry(int probe) { return probe ? mi9_keys_open() : mi9_keys_read(); }
"""
    obj = subprocess.check_output([
        'clang', '--target=aarch64-none-elf', '-std=c11', '-ffreestanding', '-fpie',
        '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
        '-mgeneral-regs-only', '-mstrict-align', '-fno-jump-tables', '-Os', '-Wall', '-Wextra', '-Werror',
        '-I', str(Path(__file__).parent), '-x', 'c', '-c', '-', '-o', '-'], input=source)
    elf = ELFFile(io.BytesIO(obj))
    assert [s.name for s in elf.iter_sections() if s['sh_flags'] & 2 and s['sh_size']] == ['.text']
    assert not any(s['sh_type'] in ('SHT_REL', 'SHT_RELA') and s['sh_size'] for s in elf.iter_sections())
    entry, = elf.get_section_by_name('.symtab').get_symbol_by_name('entry')
    return elf.get_section_by_name('.text').data(), entry['st_value']


def test():
    code, entry = compile_reader()
    base = 0x80080000
    cpu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
    cpu.mem_map(base, 4096, uc.UC_PROT_READ | uc.UC_PROT_EXEC)
    cpu.mem_write(base, code)
    cpu.mem_map(base + 4096, 4096, uc.UC_PROT_READ | uc.UC_PROT_WRITE)
    cpu.reg_write(arm.UC_ARM64_REG_SP, base + 8192)
    mask, counter, step = 0, 0, 1920
    keys = Keys(cpu, lambda: mask)

    def ticks(u, reg, cp, user):
        nonlocal counter
        assert cp[:4] == (14, 0, 3, 3) and cp.op2 == 2, cp
        counter = (counter + step) & ((1 << 64) - 1)
        u.reg_write(reg, counter)
        return 1

    cpu.hook_add(uc.UC_HOOK_INSN, ticks, aux1=arm.UC_ARM64_INS_MRS)

    def check(probe, expected, commands):
        keys.commands.clear()
        cpu.reg_write(arm.UC_ARM64_REG_X0, probe)
        cpu.reg_write(arm.UC_ARM64_REG_X30, base + 4096)
        cpu.emu_start(base + entry, base + 4096, count=200000)
        assert cpu.reg_read(arm.UC_ARM64_REG_PC) == base + 4096, 'unbounded wait'
        assert cpu.reg_read(arm.UC_ARM64_REG_SP) == base + 8192
        value = cpu.reg_read(arm.UC_ARM64_REG_W0)
        assert value == expected & 0xffffffff, (value, expected)
        assert keys.commands == commands, keys.commands

    check(1, 1, PROBE)
    for mask in range(8):
        check(0, mask, SAMPLE)
    for addr, original in keys.table.items():
        keys.table[addr] ^= 0x100 if original > 512 else 1
        check(1, 0, [])
        keys.table[addr] = original
    for i, request in enumerate(PROBE):
        keys.data[request] ^= 0x100
        check(1, 0, PROBE[:i + 1])
        keys.data[request] ^= 0x100
    print('PASS arbiter, owners, IDs, all held combinations')

    mask = 7
    for cfg in (1, 2, 3, 4 << 16, 5 << 16, 3 << 16, 0, None):
        keys.data[GPIO6, CONFIG] = 0 if cfg is None else (1 << 55) | cfg
        up = cfg in (0, 3 << 16)
        check(0, 7 if up else 5, SAMPLE if up else SAMPLE[:2])
    keys.data[GPIO6, CONFIG] = 0xffffffffffffffff
    check(0, -1, SAMPLE[:2])
    keys.data[GPIO6, CONFIG] = 1 << 55
    print('PASS GPIO mode, pull and enable, PON fallback')

    for probe, commands in ((1, PROBE), (0, SAMPLE)):
        for i, request in enumerate(commands):
            for status in (0, 3, 5, 9, 0xffffffff):
                keys.status[request] = status
                check(probe, 0 if probe else -1, commands[:i + 1])
                assert keys.polls == (20 if status == 0 else 1)
            del keys.status[request]
    for request in ((PON, LEVEL), (GPIO6, LEVEL)):
        keys.data[request] = 0xffffffff
        check(0, -1, SAMPLE[:SAMPLE.index(request) + 1])
        del keys.data[request]
    keys.pending = 19
    counter = (1 << 64) - 3840
    check(0, 7, SAMPLE)
    step = 0
    keys.status[PON, LEVEL] = 0
    check(0, -1, SAMPLE[:1])
    assert keys.polls == 8192
    print('PASS transfer faults, delayed completion, timeout, counter wrap and stall')


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('Run tests with Python assertions enabled')
    test()
