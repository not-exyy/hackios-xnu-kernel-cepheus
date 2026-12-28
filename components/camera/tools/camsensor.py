#!/usr/bin/env python3
"""Make the register tables of a camera sensor, as the kernel's camera driver reads them
(bsd/dev/board/camera.c, boot-arg cam=2 and up), out of the sensor's module file of Android's camera
stack (/vendor/lib64/camera/com.qti.sensormodule.<name>.bin of the phone: the vendor's, kept in
fw-camera/ and never in the repository; so is what this makes of it).

usage: camsensor.py MODULE.bin OUT.tab     (camsensor.py MODULE.bin -   lists the tables only)

The module file is a "QTI Chromatix Header" file: after the header a table of entry points -- the first
is a table of symbols, the second the data the symbols point into. Two versions of the parser's format
are read here, Parameter Parser V3.0.1 and V1.3.1:

V3.0.1: the entry points at 0xa8, 12 bytes each { kind, offset, size }, the symbol count at 0xa4; a symbol
is 56 bytes { id, name[32], kind, ?, parent, offset, size } (32-bit fields).

V1.3.1: the entry points at 0x98 { offset, count } -- { kind, offset, size } of 24 bytes each (64-bit
fields); a symbol is 72 bytes { id, name[32], kind, ?, offset, size } (64-bit fields).

A symbol is { id, name[32], kind, ?, offset, size }; the sensor driver's data is a C structure at the start
of the data, its strings and arrays given by (count, symbol id). The driver's structure holds the slave
address, the address/data bytes of the id read, the id's address, the id and its mask, and the power
sequences (count, symbol id) -- V3.0.1 as 32-bit words, V1.3.1 as 64-bit words. A register setting
("regSetting") is an array of 40-byte (V3.0.1, 32-bit fields) or 80-byte (V1.3.1, 64-bit fields) elements
{ slave present, slave symbol, address, data count, data symbol, address bytes, data bytes,
operation (0 write), delay present, delay symbol }, the data and the delay values found through their
symbols. The settings come in the order of the sensor driver's XML: the resolutions' own (each resolution
element names its own), then stream on, stream off, group hold on and off (after "regToRealGain"), the
slave mode's (after "slaveSettings"), the initialisation (after "initSettings"), the test pattern's off
and on (after "testPatternData").

OUT.tab: "RWCTAB02", then { slave (8-bit address), address bytes and data bytes of the id read, id
address, id, id mask, lane assignment, number of modes } as 32-bit words; per mode { width, height,
x, y, lanes (trios with C-PHY), C-PHY, settle, output pixel clock, line length, frame length,
frames a second x 1000, data type }; the power sequences "pwrup" and "pwrdn" as name[8], count and
count x { kind u16 (0 MCLK, 1 VANA, 2 VDIG, 3 VIO, 8 RESET; Android's cam_sensor kinds), value u16
(MCLK in kHz), 0 u32, delay in us u32 }; the number of tables, and each table: name[8], count, then
count x { address u16, data u16, address bytes u8, data bytes u8, operation u8, 0 u8, delay in us
u32 }. The modes' own tables are res0, res1, ...

The listing also gives each mode's colour filter order: the first word of its resolution element,
colorFilterArrangement in CamX's order (0 BGGR, 1 GBRG, 2 GRBG, 3 RGGB, 4 mono; camera.qcom.so's
TranslateColorFilterArrangement makes Android's of it by the table 3, 2, 1, 0, 5). It is not in the
table: the driver's chips[] carries it (bsd/dev/board/camera.c).
"""
import struct
import sys


def symbols301(data):
    count = struct.unpack_from('<I', data, 0xa4)[0]
    entries = [struct.unpack_from('<3I', data, 0xa8 + 12 * i) for i in range(count)]
    table, pool = entries[0][1], entries[1][1]
    syms, order, at = {}, [], table
    while at + 0x38 <= pool:
        sid = struct.unpack_from('<I', data, at)[0]
        name = data[at + 4:at + 0x24].split(b'\0')[0].decode('latin1')
        _, _, _, ref, size = struct.unpack_from('<5i', data, at + 0x24)
        syms[sid] = (name, ref, size)
        order.append(sid)
        at += 0x38
    return syms, order, pool


def symbols131(data):
    at, count = struct.unpack_from('<II', data, 0x98)
    entries = [struct.unpack_from('<3Q', data, at + 24 * i) for i in range(count)]
    table, table_size = entries[0][1], entries[0][2]
    pool = entries[1][1]
    syms, order = {}, []
    for i in range(table_size // 0x48):
        off = table + 0x48 * i
        sid, = struct.unpack_from('<Q', data, off)
        name = data[off + 8:off + 40].split(b'\0')[0].decode('latin1')
        _, _, ref, size = struct.unpack_from('<4Q', data, off + 40)
        syms[sid] = (name, ref, size)
        order.append(sid)
    return syms, order, pool


class Module:
    """One sensor module file; the differences between the parser versions are kept here."""

    def __init__(self, data):
        self.data = data
        if b'Parameter Parser V1.3.1' in data[:0x60]:
            self.v131 = True
            self.syms, self.order, self.pool = symbols131(data)
        elif b'Parameter Parser V3.0.1' in data[:0x60]:
            self.v131 = False
            self.syms, self.order, self.pool = symbols301(data)
        else:
            sys.exit('camsensor.py: not a module file of the kind known here')

    def value(self, sid):
        _, ref, size = self.syms[sid]
        return self.data[self.pool + ref:self.pool + ref + size]

    def words(self, sid):
        v = self.value(sid)
        if self.v131:
            return struct.unpack('<%dQ' % (len(v) // 8), v)
        return struct.unpack('<%dI' % (len(v) // 4), v)

    def head(self):
        """slave, address/data bytes, id address/id/mask and the two power sequences (count, symbol id)."""
        if self.v131:
            d = struct.unpack_from('<16Q', self.data, self.pool)
            return d[5], d[6], d[7], d[8], d[9], d[10], (d[12], d[13]), (d[14], d[15])
        d = struct.unpack_from('<20I', self.data, self.pool)
        return d[7], d[8], d[9], d[10], d[11], d[12], (d[14], d[15]), (d[16], d[17])

    def power(self, count, sid):
        w = self.words(sid)
        return [w[i:i + 3] for i in range(0, min(len(w), 3 * count), 3)]

    def modes(self):
        res_sid = next(s for s in self.order if self.syms[s][0] == 'resolutionData')
        raw = self.value(res_sid)
        modes, mode_tables, cfa = [], [], []
        if self.v131:
            for k in range(len(raw) // 272):
                el = raw[272 * k:272 * k + 272]
                q = struct.unpack_from('<34Q', el, 0)
                fps = struct.unpack_from('<d', el, 80)[0]
                stream = struct.unpack_from('<8Q', self.value(q[2]), 0)   # (some modules have two streams' worth here)
                data_type, x, y, width, height = stream[1:6]
                # q[12:14] describes the optional downScaleFactor. q[18:20]
                # is the count and symbol id of the register settings.
                lanes, settle, cphy, writes_sid = q[11], q[14], q[15], q[19]
                modes.append((width, height, x, y, lanes, cphy, settle, q[7], q[3], q[4], int(fps * 1000), data_type))
                cfa.append(CFA.get(q[0], str(q[0])))
                mode_tables.append(('res%d' % k, self.regsetting(writes_sid)))
            return modes, mode_tables, cfa
        for k in range(len(raw) // 196):
            w = struct.unpack_from('<49I', raw, 196 * k)
            fps = struct.unpack_from('<d', raw, 196 * k + 40)[0]
            stream = struct.unpack_from('<8I', self.value(w[2]))
            data_type, x, y, width, height = stream[1:6]
            lanes, settle, cphy, writes_sid = w[14], w[17], w[18], w[24]
            modes.append((width, height, x, y, lanes, cphy, settle, w[7], w[3], w[4], int(fps * 1000), data_type))
            cfa.append(CFA.get(w[0], str(w[0])))
            mode_tables.append(('res%d' % k, self.regsetting(writes_sid)))
        return modes, mode_tables, cfa

    def regsetting(self, sid):
        """An array of register settings: (address, data, address bytes, data bytes, operation, delay in us) each."""
        _, ref, size = self.syms[sid]
        fmt, step, width = ('<10Q', 80, 8) if self.v131 else ('<10I', 40, 4)
        writes = []
        for k in range(size // step):
            (has_slave, slave_sid, address, count, data_sid, address_bytes, data_bytes, operation, has_delay,
             delay_sid) = struct.unpack_from(fmt, self.data, self.pool + ref + step * k)
            v = self.value(data_sid)
            values = struct.unpack('<%dQ' % (len(v) // 8), v) if self.v131 else struct.unpack('<%dI' % (len(v) // 4), v)
            delay = 0
            if has_delay:
                dv = self.value(delay_sid)
                delay = struct.unpack('<Q' if len(dv) >= 8 else '<I', dv)[0]
            for val in values[:max(count, 1)]:
                writes.append((address, val, address_bytes, data_bytes, operation, delay))
        return writes


TYPES = {0: 'MCLK', 1: 'VANA', 2: 'VDIG', 3: 'VIO', 4: 'VAF', 8: 'RESET', 9: 'STANDBY'}
CFA = {0: 'BGGR', 1: 'GBRG', 2: 'GRBG', 3: 'RGGB', 4: 'mono'}


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    data = open(sys.argv[1], 'rb').read()
    if not data.startswith(b'QTI Chromatix Header'):
        sys.exit('camsensor.py: not a module file of the kind known here')
    mod = Module(data)
    syms, order = mod.syms, mod.order
    slave, address_bytes, data_bytes, id_address, chip_id, id_mask, up, down = mod.head()
    power = {'pwrup': mod.power(*up), 'pwrdn': mod.power(*down)}
    modes, mode_tables, cfa = mod.modes()
    lane_sid = next((s for s in order if syms[s][0] == 'laneAssign'), None)
    lane_assign = struct.unpack('<H', mod.value(lane_sid)[:2])[0] if lane_sid is not None and syms[lane_sid][2] >= 2 else 0

    roles = {'regToRealGain': ['on', 'off', 'holdon', 'holdoff'], 'initSettings': ['init'], 'testPatternData': ['tpgoff', 'tpgon']}
    tables, after, used = [], '', {}
    raw = mod.value(next(s for s in order if syms[s][0] == 'resolutionData'))
    if mod.v131:
        mode_sids = {struct.unpack_from('<34Q', raw, 272 * k)[19] for k in range(len(raw) // 272)}
    else:
        mode_sids = {struct.unpack_from('<49I', raw, 196 * k)[24] for k in range(len(raw) // 196)}
    for sid in order:
        name = syms[sid][0]
        if name != 'regSetting':
            if name not in ('slaveAddr', 'registerData', 'delayUs'):
                after = name
            continue
        if sid in mode_sids:
            continue
        names = roles.get(after, [])
        n = used.get(after, 0)
        used[after] = n + 1
        if n < len(names):
            tables.append((names[n], mod.regsetting(sid)))
    tables = mode_tables + tables

    print(f'camsensor.py: slave {slave:#x}, id {chip_id:#x} at {id_address:#x} ({address_bytes}/{data_bytes} bytes, mask {id_mask:#x}), '
          f'lane assignment {lane_assign:#x}')
    for name in ('pwrup', 'pwrdn'):
        print(f'  {name}: ' + ' '.join(f'{TYPES.get(t, t)}={v}+{d}ms' for t, v, d in power[name]))
    for k, m in enumerate(modes):
        print(f'  mode {k}: {m[0]}x{m[1]} at {m[2]},{m[3]} dt {m[11]:#x}, {m[4]} {"trio(s), C-PHY" if m[5] else "lane(s), D-PHY"}, '
              f'settle {m[6]}, pixel clock {m[7]}, line {m[8]}, frame {m[9]}, {m[10] / 1000:.2f} fps, {cfa[k]}')
    for name, writes in tables:
        print(f'  {name}: {len(writes)} writes: ' + ' '.join(f'{a:x}={v:x}' + (f'+{d}us' if d else '') for a, v, _, _, _, d in writes[:10]) +
              (' ...' if len(writes) > 10 else ''))
    if sys.argv[2] == '-':
        return
    out = bytearray(b'RWCTAB02')
    out += struct.pack('<8I', slave, address_bytes, data_bytes, id_address, chip_id, id_mask, lane_assign, len(modes))
    for m in modes:
        out += struct.pack('<12I', *m)
    for name in ('pwrup', 'pwrdn'):
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(power[name]))
        for t, v, d in power[name]:
            out += struct.pack('<HHBBBBI', t, v // 1000 if t == 0 else v, 0, 0, 0, 0, d * 1000)
    out += struct.pack('<I', len(tables))
    for name, writes in tables:
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(writes))
        for a, v, ab, db, op, d in writes:
            out += struct.pack('<HHBBBBI', a, v, ab, db, op, 0, d)
    open(sys.argv[2], 'wb').write(out)
    print(f'camsensor.py: {sys.argv[2]}: {len(out)} bytes')


main()
