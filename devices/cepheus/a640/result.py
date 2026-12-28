"""Verify one saved cepheus diagnostic run and write its result.json without accessing the phone."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import tempfile
import zlib


def require(condition, message):
    if not condition:
        raise ValueError(message)


def record(data):
    return {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}


def read_json(path):
    return json.loads(path.read_text())


def checked(path, expected):
    data = path.read_bytes()
    require(record(data) == expected, f'Hash or length mismatch: {path}')
    return data


def xnup_payloads(data):
    require(len(data) >= 32 and data[:4] == b'XNUP' and
            struct.unpack_from('<I', data, 4)[0] == len(data) - 8, 'Invalid XNUP header')
    at = 8
    payloads = {}
    for name in ('kernel', 'ramdisk', 'identity', 'platform', 'cmdline'):
        tag, length, flags = struct.unpack_from('<16sII', data, at)
        at += 24
        end = at + length
        padded = end + (-length % 16)
        require(tag == name.encode().ljust(16, b'\0') and not flags and
                length and padded <= len(data) and not any(data[end:padded]),
                f'Invalid XNUP entry: {name}')
        payloads[name] = memoryview(data)[at:end]
        at = padded
    require(data[at:] == bytes(24), 'Invalid XNUP terminator')
    return payloads


def check_screen(raw, png, geometry):
    match = re.search(r'^screen: (\d+) (\d+) (\d+)$', geometry, re.M)
    require(match is not None, 'Missing framebuffer geometry')
    width, height, stride = map(int, match.groups())
    require(0 < width <= 8192 and 0 < height <= 8192 and width * 4 <= stride <= 65536 and
            len(raw) == stride * height, 'Invalid raw framebuffer length or stride')
    require(png.startswith(b'\x89PNG\r\n\x1a\n'), 'Invalid PNG signature')
    offset = 8
    chunks = []
    compressed = bytearray()
    while offset < len(png):
        size, kind = struct.unpack_from('>I4s', png, offset)
        body = png[offset + 8:offset + 8 + size]
        crc, = struct.unpack_from('>I', png, offset + 8 + size)
        require(zlib.crc32(kind + body) == crc, 'Bad PNG CRC')
        chunks.append(kind)
        if kind == b'IHDR':
            require(body == struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0), 'PNG geometry or colour format mismatch')
        if kind == b'IDAT':
            compressed.extend(body)
        offset += 12 + size
    require(chunks == [b'IHDR', b'IDAT', b'IEND'] and size == 0, 'Unexpected capture-live PNG layout')
    expected_size = (width * 3 + 1) * height
    inflater = zlib.decompressobj()
    pixels = inflater.decompress(compressed, expected_size + 1)
    require(len(pixels) == expected_size and inflater.eof and not inflater.unused_data, 'Invalid PNG pixel stream')
    for y in range(height):
        start = y * (width * 3 + 1)
        rgb = pixels[start + 1:start + 1 + width * 3]
        bgra = raw[y * stride:y * stride + width * 4]
        require(pixels[start] == 0 and all(rgb[c::3] == bgra[2-c::4] for c in range(3)),
                f'PNG differs from captured framebuffer on row {y}')
    return {'width': width, 'height': height, 'stride': stride}


def hfi_plan_matches(text):
    # Recompute the two resource-local indices from the ARC arrays logged on the phone.
    rails = {}
    for name in ('gfx.lvl', 'cx.lvl', 'mx.lvl'):
        entries = re.findall(r'^adreno: A640 HFI ARC ' + re.escape(name) +
                             r'\[(\d+)\]=(\d+)$', text, re.M)
        levels = [int(value) for _, value in entries]
        if (not levels or levels[0] != 0 or levels != sorted(set(levels)) or
                [int(index) for index, _ in entries] != list(range(len(levels)))):
            return False
        rails[name] = levels
    for device, name, opps in [
            ('GPU', 'gfx.lvl', [(0, 0), (257000, 64), (345000, 128),
                                 (427000, 192), (499200, 224), (585000, 256)]),
            ('GMU', 'cx.lvl', [(0, 0), (200000, 48)])]:
        suffix = ' acd=0xffffffff' if device == 'GPU' else ''
        rows = re.findall(r'^adreno: A640 HFI ' + device +
                          r'\[(\d+)\] kHz=(\d+) required=(\d+) vote=(0x[0-9a-fA-F]+)' +
                          suffix + '$', text, re.M)
        if len(rows) != len(opps):
            return False
        for i, (row, (frequency, level)) in enumerate(zip(rows, opps)):
            primary = next((j for j, v in enumerate(rails[name]) if v >= level), None)
            if primary is None:
                return False
            selected = rails[name][primary]
            mx = next((j for j, v in enumerate(rails['mx.lvl']) if v >= selected),
                      len(rails['mx.lvl']) - 1)
            if tuple(int(x, 0) for x in row) != (i, frequency, level, selected << 16 | mx << 8 | primary):
                return False
    return True


def ddr_smem_observations(lines, allow_v11=False):
    prefix = 'adreno: DDR SMEM '
    records = [line.removeprefix(prefix) for line in lines if line.startswith(prefix)]
    identity = [line for line in lines if line.startswith('adreno: SMEM socinfo:')]
    if (len(identity) != 1 or not re.fullmatch(r'adreno: SMEM socinfo: format (?:0x)?[0-9a-f]+, SoC 0x153, revision 2\.\d+', identity[0])
            or not records or lines.index(identity[0]) >= lines.index(prefix + records[0]) or len(records) not in (3, 4, 5)):
        return None
    items = {}
    for row, (item, name) in zip(records, [(474, 'CLOCK_INFO'), (473, 'CPR_CONFIG'), (604, 'DDR_AOP')]):
        match = re.fullmatch(rf'global {item} {name} present=([01]) bytes=(\d+)', row)
        if not match:
            return None
        present, size = map(int, match.groups())
        if size > 0x200000 or (not present and size):
            return None
        items[str(item)] = {'name': name, 'present': bool(present), 'bytes': size if present else None}
    info = {'global_items': items, 'candidate_604_header': None, 'table_crc32': None}
    size = items['604']['bytes']
    if size is None or size < 20:
        return info if len(records) == 3 else None
    if len(records) < 4:
        return None
    header = re.fullmatch(r'604 candidate version=(\d+)\.(\d+) MC bytes=(\d+) offset=(\d+) SHUB bytes=(\d+) offset=(\d+)', records[3])
    if not header:
        return None
    major, minor, mc, m, shub, s = map(int, header.groups())
    if max(major, minor, mc, m, shub, s) > 65535:
        return None
    info['candidate_604_header'] = {'major': major, 'minor': minor, 'mc': {'bytes': mc, 'offset': m},
                                    'shub': {'bytes': shub, 'offset': s}}
    if len(records) == 5:
        crc = re.fullmatch(r'604 verified spans CRC32 MC=([0-9a-f]{8}) SHUB=([0-9a-f]{8})', records[4])
        v1 = (major, minor, mc, shub) == (1, 0, 520, 320)
        v11 = allow_v11 and (size, major, minor, mc, m, shub, s) == (1033, 1, 1, 520, 24, 320, 544)
        if (not crc or not (v1 or v11) or m % 4 or s % 4 or
                min(m, s) < 20 or max(m + mc, s + shub) > size or (m < s + shub and s < m + mc)):
            return None
        info['table_crc32'] = {'mc': crc[1], 'shub': crc[2]}
    return info


def rsc_history_observations(lines):
    prefix = 'adreno: RSC history '
    records = [line.removeprefix(prefix) for line in lines if line.startswith(prefix)]
    if (len(records) < 4 or records[-1] != 'retained slots only; applied AP rail votes unknown' or
            'adreno: A640 ARC coverage for the reference OPPs: confirmed' not in lines):
        return None
    config = re.fullmatch(r'DRV2 config=(0x[0-9a-f]+) ACTIVE=2 slots=16 idle=1 stable=1', records[0])
    if not config:
        return None
    cfg = int(config[1], 16)
    if ((cfg >> 12) & 63, cfg >> 27) != (8, 16):
        return None
    rails = {}
    for name in ('cx.lvl', 'mx.lvl'):
        found = [hit for line in lines if (hit := re.fullmatch(
            r'adreno: ARC ' + re.escape(name) + r' at (0x[0-9a-f]+): (\d+) levels, highest \d+, required >= \d+', line))]
        if len(found) != 1 or not 0 < int(found[0][2]) <= 256:
            return None
        rails[name] = (int(found[0][1], 16), int(found[0][2]))
    if not all(address for address, _ in rails.values()) or rails['cx.lvl'][0] == rails['mx.lvl'][0]:
        return None
    pos = 1
    sets = []
    word = r'(0|0x[0-9a-f]{1,8})'
    for n in range(2):
        matches = []
        while pos < len(records) and (row := re.fullmatch(
                rf'TCS{n} slot=(\d+) (cx\.lvl|mx\.lvl) enabled=([01]) MSGID={word} DATA={word} comparable=([01])',
                records[pos])):
            pos += 1
            slot, enabled, msgid, data = int(row[1]), bool(int(row[3])), int(row[4], 0), int(row[5], 0)
            rail = row[2]
            comparable = (msgid & ~0x100) == 0x10008 and data < rails[rail][1]
            if (slot >= 16 or (matches and slot <= matches[-1]['slot']) or comparable != bool(int(row[6]))):
                return None
            matches.append(dict(slot=slot, rail=rail, enabled=enabled, msgid=msgid, data=data, comparable=comparable))
        if pos >= len(records):
            return None
        summary = re.fullmatch(rf'TCS{n} CMD_ENABLE={word} nonzero=(\d+) matches=(\d+) comparable=(\d+)', records[pos])
        if not summary:
            return None
        mask, nonzero, count, comparable = int(summary[1], 0), *map(int, summary.groups()[1:])
        if (mask > 0xffff or not count <= nonzero <= 16 or count != len(matches) or
                comparable != sum(m['comparable'] for m in matches) or
                any(m['enabled'] != bool(mask & (1 << m['slot'])) for m in matches)):
            return None
        sets.append(dict(index=n, cmd_enable=mask, nonzero_addresses=nonzero, matches=count,
                         comparable_writes=comparable, slots=matches))
        pos += 1
    return {'config': cfg, 'active_tcs': sets} if pos == len(records) - 1 else None


def texture_verification(text):
    """Require every target, its guards and the corresponding hardware fence."""
    legacy = ('sample16', 'blend16', 'blend8', 'mrt', 'fetch1', 'fetch2')
    extended = legacy + ('dual', 'dualoff', 'coverage1', 'overlap')
    summary = re.findall(r'^CEPHEUS_TEXTURE trials=(\d+) passed=(\d+) verified=(\d+)$', text, re.M)
    if len(summary) != 1 or summary[0] not in (('6', '6', '1'), ('10', '10', '1')):
        return False
    tests = legacy if summary[0][0] == '6' else extended
    statuses = re.findall(r'^CEPHEUS_TEXTURE test=(\w+) status=(\d+) fence=(\d+) passed=(\d+) fresh=(\d+) error=(.*)$', text, re.M)
    if [row[0] for row in statuses] != list(tests):
        return False
    fences = [int(row[2]) for row in statuses]
    if not fences or fences[0] <= 0 or any(b <= a for a, b in zip(fences, fences[1:])):
        return False
    if any((row[1], row[3], row[4], row[5]) != ('4', '1', '1', 'none') for row in statuses):
        return False
    targets = re.findall(r'^CEPHEUS_TEXTURE test=(\w+) target=(\d+) pixels=(\d+) expected=(\S+) first=(\S+) wrong=(\d+) guard_pixels=(\d+) guard_value=(\S+) guards=(\d+) bad_x=(-?\d+) bad_y=(-?\d+) bad_value=(\S+)$', text, re.M)
    expected_targets = {(name, str(target)) for name in tests
                        for target in range(2 if name in ('mrt', 'coverage1', 'overlap') else 1)}
    if len(targets) != len(expected_targets) or {(row[0], row[1]) for row in targets} != expected_targets:
        return False
    for row in targets:
        if (row[2], row[5], row[6], row[8], row[9], row[10]) != ('4096', '0', '260', '0', '-1', '-1'):
            return False
        try:
            if int(row[3], 0) != int(row[4], 0) or int(row[11], 0) != 0:
                return False
        except ValueError:
            return False
    completed = set()
    for row in re.findall(r'^adreno-native: user fence=(\d+) observed=(\d+) RPTR=(\d+) WPTR=(\d+) fault=(0x[0-9a-f]+|0) gpu_fsr=(0x[0-9a-f]+|0) gmu_fsr=(0x[0-9a-f]+|0) global=(0x[0-9a-f]+|0)$', text, re.M):
        fence, observed, read, write, fault, graphics, gmu, global_fault = [int(v, 0) for v in row]
        if fault or global_fault or (graphics | gmu) & 0xc00001fe:
            return False
        if fence > 0 and observed >= fence and read == write:
            completed.add(fence)
    return all(fence in completed for fence in fences) and 'CEPHEUS_TEXTURE result=0 holding for diagnostic reset' in text


# Interpret each diagnostic from its saved hardware and client evidence.
def diagnostic(stage, log):
    lines = [line for line in log.splitlines() if line.startswith(('adreno:', 'adreno-native:', 'CEPHEUS_METAL ', 'CEPHEUS_MTL ', 'CEPHEUS_AIR ', 'CEPHEUS_TEXTURE ', 'DTBRESULT '))]
    text = '\n'.join(lines)
    if stage == 'ca-software':
        ca = [line for line in log.splitlines() if any(key in line for key in ('fps:', 'last swap', 'CEPHEUS_CPU', 'CEPHEUS_RESOURCES'))]
        shown = re.findall(r"the last swap's surface (\d+): its last GPU submission 0 ", log)
        good = any(int(sid) > 0 for sid in shown) and 'adreno-native: user fence=' not in log
        return {'stage': stage, 'verdict': 'software_compositor_observed' if good else 'inconclusive', 'lines': ca}
    if stage == 'native-ca':
        ca = [line for line in log.splitlines() if any(key in line for key in ('HakiosMetal', 'present', 'swap', 'refused:', 'adreno-native:', 'fault'))]
        devices = {int(pid) for pid in re.findall(r'HakiosMetal\[backboardd (\d+)\]: device: Adreno \(hakios-metal, chip 0x6040001\)', log)}
        metrics = []
        for row in re.findall(r'HakiosMetal\[backboardd (\d+)\]: fps: ([\d.]+) frames/s over ([\d.]+) s \((\d+) presented, (\d+) command buffers\); GPU busy ([\d.]+) ms[^\n]*?, ([\d.]+) draws, ([\d.]+) dispatches, ([\d.]+) copies or clears;', log):
            metrics.append(dict(zip(('pid', 'drawable_fps', 'seconds', 'drawable_presents', 'command_buffers', 'gpu_busy_ms', 'draws_per_buffer', 'dispatches_per_buffer', 'copies_per_buffer'), [int(row[0]), float(row[1]), float(row[2]), int(row[3]), int(row[4]), *map(float, row[5:])])))
        completed = set()
        bad = []
        pattern = r'adreno-native: user fence=(\d+) observed=(\d+) RPTR=(\d+) WPTR=(\d+) fault=(0x[0-9a-f]+|0) gpu_fsr=(0x[0-9a-f]+|0) gmu_fsr=(0x[0-9a-f]+|0) global=(0x[0-9a-f]+|0)\b'
        for row in re.findall(pattern, log):
            fence, observed, rptr, wptr, fault, graphics, gmu, global_fault = [int(v, 0) for v in row]
            if fault or global_fault or (graphics | gmu) & 0xc00001fe:
                bad.append(row)
            elif fence and observed >= fence:
                completed.add(fence)
        found = {int(sid) for sid in re.findall(r'the last swap: surfaces (\d+) \d+ \d+ \d+ \(found 1 ', log)}
        swaps = [{'surface': int(sid), 'fence': int(fence)} for sid, fence in re.findall(r"the last swap's surface (\d+): its last GPU submission (\d+)\b", log)]
        verified_swaps = [row for row in swaps if row['surface'] in found and row['surface'] > 0 and row['fence'] in completed]
        positive = any(row['pid'] in devices and row['command_buffers'] > 0 and row['gpu_busy_ms'] > 0 and row['draws_per_buffer'] > 0 for row in metrics)
        command = re.search(r'^cmdline: (.+)$', log, re.M)
        if command and not any(word.split('=', 1)[0] == 'metal_fps' for word in command[1].split()):
            # Profiling-free runs still tie the compositor's pipeline and framebuffer
            # client to an actual GPU submission and its completed display fence.
            frame_clients = {int(pid) for pid in re.findall(
                r'MiniIOMobileFramebuffer: opened by backboardd\[(\d+)\], type 0', log)}
            pipelines = {int(pid) for pid in re.findall(r'HakiosMetal\[backboardd (\d+)\]: linked ', log)}
            submitted = {int(fence) for fence in re.findall(
                r'tl: Q (\d+) at \d+: [1-9]\d* buffers, \d+ big, [1-9]\d* words', log)}
            positive = bool(devices & frame_clients & pipelines) and any(
                row['fence'] in submitted for row in verified_swaps)
        good = positive and bool(verified_swaps) and not bad
        return {'stage': stage, 'verdict': 'ca_compositor_verified' if good else 'inconclusive', 'lines': ca,
                'metrics': metrics, 'gpu_linked_swaps': verified_swaps, 'faulted_submissions': bad,
                'refused': [line for line in ca if 'refused:' in line],
                'scope': 'CoreAnimation direct-IOSurface submission and display handoff; visible scene requires separate review; drawable presents may remain zero'}
    if stage == 'native-metal-texture':
        return {'stage': stage, 'verdict': 'metal_texture_verified' if texture_verification(text) else 'inconclusive', 'lines': lines}
    if stage == 'native-metal-air':
        good = all(marker in text for marker in (
            'CEPHEUS_AIR library bytes=7957 functions=3',
            'CEPHEUS_AIR compute round=0 words=64 wrong=0 guards=0',
            'CEPHEUS_AIR compute round=1 words=64 wrong=0 guards=0',
            'CEPHEUS_AIR command=render status=4 error=none',
            'CEPHEUS_AIR render pixels=4096 wrong=0 first=0xff804020 last=0xff804020',
            'CEPHEUS_AIR verified=1'))
        good = good and text.count('CEPHEUS_AIR command=compute status=4 error=none') == 2
        pointers = re.findall(r'^adreno-native: user fence=(\d+) observed=(\d+) RPTR=(\d+) WPTR=(\d+) fault=0 gpu_fsr=(0x[0-9a-f]+|0) gmu_fsr=(0x[0-9a-f]+|0) global=0$', text, re.M)
        good = good and len({p[0] for p in pointers if int(p[0]) and int(p[1]) >= int(p[0]) and
                            p[2] == p[3] and (int(p[4], 0) | int(p[5], 0)) & 0xc00001fe == 0}) >= 3
        return {'stage': stage, 'verdict': 'metal_air_verified' if good else 'inconclusive', 'lines': lines}
    if stage == 'native-metal':
        good = 'CEPHEUS_MTL verified=1 status=4 wrong=0 guards=0 error=none' in text
        pointers = re.findall(r'^adreno-native: user fence=(\d+) observed=(\d+) RPTR=(\d+) WPTR=(\d+) fault=0 gpu_fsr=(0x[0-9a-f]+|0) gmu_fsr=(0x[0-9a-f]+|0) global=0$', text, re.M)
        good = good and any(int(p[0]) != 0 and int(p[1]) >= int(p[0]) and p[2] == p[3] and
                            (int(p[4], 0) | int(p[5], 0)) & 0xc00001fe == 0 for p in pointers)
        good = good and 'class=HakiosMetalDevice' in text
        return {'stage': stage, 'verdict': 'metal_api_verified' if good else 'inconclusive', 'lines': lines}
    if stage == 'native-runtime':
        rounds = re.findall(r'^CEPHEUS_METAL compute round=([01]) verified=1 fence=(\d+) wrong=0 guards=0 iova=0x[0-9a-f]+ error=$', text, re.M)
        image = re.search(r'^CEPHEUS_METAL render verified=1 fence=(\d+) pixels=4096 wrong=0 faults=0 error=$', text, re.M)
        pointers = re.findall(r'^adreno-native: user fence=(\d+) observed=(\d+) RPTR=(\d+) WPTR=(\d+) fault=0(?: gpu_fsr=(0x[0-9a-f]+|0) gmu_fsr=(0x[0-9a-f]+|0) global=0)?$', text, re.M)
        good = len(rounds) == 2 and [r[0] for r in rounds] == ['0', '1'] and bool(image)
        fences = [int(r[1]) for r in rounds] + ([int(image[1])] if image else [])
        good = good and len(set(fences)) == 3 and all(fences)
        good = good and all(any(int(p[0]) == f and int(p[1]) >= f and p[2] == p[3] and
                               (not p[4] or (int(p[4], 0) | int(p[5], 0)) & 0xc00001fe == 0)
                               for p in pointers) for f in fences)
        good = good and 'CEPHEUS_METAL userland verified=1 chip=0x06040001' in text
        good = good and 'CEPHEUS_METAL ufs sha256=33c4d1933da6f0dc87d07440039ce055aafcabb7b3d15db3f44b5ba1bd56077f' in text
        return {'stage': stage, 'verdict': 'native_userland_verified' if good else 'inconclusive', 'lines': lines}
    markers = {
        'inventory': ['DTBRESULT boot ok', 'DTBRESULT dtbo ok'],
        'socinfo': [r'adreno: SMEM socinfo: format \S+, SoC 0x153, revision \d+\.\d+'],
        'gcc': [rf'adreno: GCC {name} CBCR \S+' for name in
                ('gpu_cfg_ahb', 'gpu_memnoc_gfx', 'gpu_snoc_dvm_gfx', 'ddrss_gpu_axi')],
        'hfi-plan': ['adreno: A640 HFI PERF_TABLE prepared in RAM: 6 GPU, 2 GMU, 59 words; unsent'],
        'vayu-hfi': ['adreno: A640 vayu HFI table words=210 first=6 stride=12 queues=3 active=3'] + [
            f'adreno: A640 vayu HFI queue {i} start={0x60006350 + i * 0x1000:#x} words=1024 '
            f'type={kind:#x} rxwm=1 txwm=1 rxreq=1' for i, kind in enumerate((0xa00, 0xa01, 0x2802))],
        'rpmh': ['adreno: A640 ARC coverage for the reference OPPs: confirmed'],
        'clock-vote': [r'adreno: SM8150 DDRSS GPU AXI clock acknowledged \(CBCR \S+\); AP vote released \(CBCR \S+\)'],
        'firmware': [r'adreno: A640 verified stock firmware in md1; SQE .+ ZAP PT_LOAD \d+ bytes',
                     r'adreno: A640 GMU payload bytes: ITCM .+ D-cache \d+'],
        'parent': [r'adreno: AOP QMP at .+', r'adreno: CX parent cx\.lvl: .+GPUCC access deferred'],
        'pas-caps': [r'adreno: A640 PAS_IS_SUPPORTED\(13\): rc -?\d+ result \S+ \(capability query only\)'],
        'rsc': [rf'adreno: DRV2 \w+ TCS{i} CMD_ENABLE \S+, cx\.lvl slots \S+, mx\.lvl slots \S+' for i in range(8)] +
               ['adreno: only enabled public command slots sampled; applied AP rail votes remain unknown'],
    }
    if stage in ('native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute'):
        mode = {'native-owner': 1, 'native-cp': 2, 'native-blit': 3, 'native-render': 5, 'native-compute': 4}[stage]
        lease = re.findall(r'^adreno-native: lease op=(\d+) result=(\d+) held=(\d+) cx=(\d+) mx=(\d+) blocked=(\d+) generation=([0-9a-f]+)$', text, re.M)
        good = bool(lease) and all(row[1] == '0' and row[5] == '0' and
                                  2 <= int(row[3]) <= 7 and 2 <= int(row[4]) <= 7 for row in lease)
        good = good and [int(row[0]) for row in lease] == ([1, 2, 3] if mode == 1 else [1, 2, 2])
        good = good and f'adreno-native: mode={mode} ufs-and-owner-verified=1 ' in text
        if mode == 2:
            cp = re.search(r'A640 native submit=20 complete=20 RPTR=20 WPTR=20 fence=(0x[0-9a-f]+) expected=(0x[0-9a-f]+) marker=0x600dc0de CPfault=0 GMUfsr=0x400 GPUfsr=0x400 global=0 GXoff=1 reset=1', text)
            good = good and 'adreno-native: engine completed=1;' in text and bool(cp)
            good = good and int(cp[1], 16) == int(cp[2], 16) != 0
        if mode == 3:
            good = good and 'adreno-native: engine completed=1;' in text
            good = good and bool(re.search(r'A640 native blit verified=1 compared=1024 wrong=0 .*color_fence=0xc0c0c0c cache_fence=0xd0e0d0e marker=0x424c4954 RPTR=132 WPTR=132$', text, re.M))
        if mode == 5:
            raster = re.search(r'A640 native render verified=1 compared=4096 wrong=0 guards=0 .*color=1 cache=2 fence=(0x[0-9a-f]+) expected=(0x[0-9a-f]+) submitted=721 completed=721 RPTR=721 WPTR=721$', text, re.M)
            good = good and 'adreno-native: engine completed=1;' in text and bool(raster)
            good = good and int(raster[1], 16) == int(raster[2], 16) != 0
        if mode == 4:
            compute = re.search(r'A640 native compute verified=1 compared=64 wrong=0 guards=0 .*rb=1 cache=2 fence=(0x[0-9a-f]+) expected=(0x[0-9a-f]+) submitted=257 completed=257 RPTR=257 WPTR=257$', text, re.M)
            good = good and 'adreno-native: engine completed=1;' in text and bool(compute)
            good = good and int(compute[1], 16) == int(compute[2], 16) != 0
        return {'stage': stage, 'verdict': {1: 'native_owner_verified', 2: 'native_cp_verified', 3: 'native_blit_verified',
                                         5: 'native_render_verified', 4: 'native_compute_verified'}[mode]
                if good else 'inconclusive', 'lines': lines}
    required = markers.get('rsc' if stage == 'rsc-uboot' else stage, [])
    matches = all(re.search('^' + marker + '$', text, re.M) for marker in required)
    outcome = 'observed' if required and matches else 'inconclusive'
    if outcome == 'observed':
        if stage == 'hfi-plan' and not hfi_plan_matches(text):
            outcome = 'inconclusive'
        if stage == 'parent':
            outcome = 'gpucc_deferred'
        if stage == 'pas-caps' and 'PAS_IS_SUPPORTED(13): rc 0 result 0 (' in text:
            outcome = 'pas_id_13_reported_unsupported'
        if stage in ('rsc', 'rsc-uboot') and 'snapshot incomplete' in text:
            outcome = 'inconclusive'
    report = {'stage': stage, 'verdict': outcome, 'lines': lines}
    if stage == 'drv2-consumers':
        registers = dict(disp_ahb='0010b00c', disp_hf_axi='0010b038', disp_sf_axi='0010b03c',
                         usb_gate_f00c='0010f00c', usb_master='0010f010', usb_sleep='0010f014',
                         usb_mock_utmi='0010f018', usb_master_cmd='0010f01c', usb_master_cfg='0010f020',
                         ufs_axi='00177010', ufs_axi_cmd='00177020', ufs_axi_cfg='00177024')
        rows = re.findall(r'^adreno: DRV2 consumer GCC (\w+) ([0-9a-f]{8})=([0-9a-f]{8})$', text, re.M)
        if [(name, address) for name, address, _ in rows] == list(registers.items()):
            report['gcc'] = {name: {'address': f'0x{address}', 'value': f'0x{value}'}
                             for name, address, value in rows}
            report['verdict'] = 'gcc_consumer_state_read'
        report['applied_ap_rail_votes'] = None
    if stage == 'rsc-history':
        report['applied_ap_rail_votes'] = None
        observation = rsc_history_observations(lines)
        if observation:
            report.update(observation)
            report['verdict'] = 'stable_idle_active_slots_read'
    if stage in ('ddr-smem', 'ddr-smem-v11'):
        inventory = ddr_smem_observations(lines, stage == 'ddr-smem-v11')
        if inventory:
            report.update(inventory)
            report['verdict'] = ('ddr_smem_fingerprints_read' if inventory['table_crc32']
                                 else 'ddr_smem_directory_read')
    if stage == 'arc-mol':
        report['published_mol'] = {}
        for rail in ('cx', 'mx'):
            rows = re.findall(r'^adreno: A640 ' + rail + r'\.mol slave=3 address=0 aux_u16=([0-9]+)$',
                              text, re.M)
            counts = re.findall(r'^adreno: A640 ' + rail + r'\.mol valid entries=(\d+)$', text, re.M)
            if len(rows) == 1 and counts == ['1'] and 0 < int(rows[0]) <= 65535:
                report['published_mol'][rail] = int(rows[0])
        if (set(report['published_mol']) == {'cx', 'mx'} and
                'adreno: A640 ARC coverage for the reference OPPs: confirmed' in lines):
            report['verdict'] = 'published_mol_read'
        report['applied_rail_vote'] = None
    if stage in ('cx-trial', 'gmu-clocks', 'gmu-parent'):
        expected = [
            'initial GDSCR=0x222001 HW_CTRL=0x5ff4',
            'requesting CX on',
            'on=1 GDSCR=0xf8222000 HW_CTRL=0x80001fe0',
            'restoring SW_COLLAPSE',
            'on=1 restored=1 GDSCR=0x222001 HW_CTRL=0x5ff4',
        ]
        observations = [line.removeprefix('adreno: A640 CX trial: ') for line in lines
                        if line.startswith('adreno: A640 CX trial: ')]
        if observations == ['sampling GPUCC CX GDSCR and HW_CTRL', *expected]:
            report['verdict'] = 'cx_enabled_and_restored'
            if stage == 'gmu-parent':
                fields = ('mode', 'user_ctl', 'opmode', 'pll_vote', 'branch_vote')
                pattern = (r'^adreno: A640 GMU parent (before-CX|held-CX|after-release): '
                           r'MODE=(\w+) USER_CTL=(\w+) OPMODE=(\w+) PLL_VOTE=(\w+) BRANCH_VOTE=(\w+)$')
                raw = list(re.finditer(pattern, text, re.M))
                report['power_vote_level'] = None
                report['clock_measurement_hz'] = None
                if [m[1] for m in raw] == ['before-CX', 'held-CX', 'after-release']:
                    rows = [{k: int(v, 0) for k, v in zip(fields, m.groups()[1:])} for m in raw]
                    report['gcc_snapshots'] = dict(zip([m[1] for m in raw], rows))
                    gpucc = 'adreno: A640 GMU parent GPUCC: CMD=0x80000000 CFG=0 CX_GMU=0x80004220 GX_GMU=0x80000000 CXO=0x1'
                    held = 'adreno: A640 GMU parent: held_GPUCC_stable=1 held_GCC_same=1'
                    final = 'adreno: A640 GMU parent: CX_released=1 final_GCC_same=1'
                    ordered = [raw[0].start(), text.find('adreno: A640 CX trial: requesting CX on'),
                               text.find('adreno: A640 CX trial: ' + expected[2]), text.find(gpucc),
                               raw[1].start(), text.find(held), text.find('adreno: A640 CX trial: ' + expected[-1]),
                               raw[2].start(), text.find(final)]
                    if (rows[0] == rows[1] == rows[2] and 0xffffffff not in rows[0].values()
                            and min(ordered) >= 0 and ordered == sorted(ordered)):
                        report['verdict'] = 'gmu_parent_sampled_cx_restored'
                version = re.search(r'^adreno: SMEM RPM image name: ([ -~]{1,75})$', text, re.M)
                report['smem_rpm_name'] = version[1] if version else None
            if stage == 'gmu-clocks':
                begin = text.index('adreno: A640 CX trial: ' + expected[2])
                end = text.index('adreno: A640 CX trial: ' + expected[3], begin)
                clock = text[begin:end].splitlines()[1:]
                verified_fw = re.search(r'^adreno: A640 verified stock firmware in md1; SQE 0x16ee190 GMU 0x20000105 \(7 blocks\) ZAP PT_LOAD 1968 bytes$', text[:begin], re.M)
                if verified_fw and len(clock) == 3 and re.fullmatch(
                    r'adreno: A640 GMU root initial CMD=0x80000000 CFG=0 CX_GMU=0x80004220 GX_GMU=0x80000000 CXO=0x1',
                    clock[0]) and clock[1:] == ['adreno: A640 GMU root requesting isolated XO clock',
                                                'adreno: A640 GMU root on=1 restored=1 CMD_at_poll=0x2']:
                    report['verdict'] = 'gmu_xo_root_enabled_and_restored'
    if stage in ('rsc', 'rsc-uboot'):
        slots = re.findall(r'^adreno: DRV2 (active|sleep|wake) TCS(\d+) CMD_ENABLE (\w+), cx\.lvl slots (\w+), mx\.lvl slots (\w+)$', text, re.M)
        report['tcs'] = [{'set': group, 'index': int(index), 'cmd_enable': int(mask, 0),
                          'cx_slots': int(cx, 0), 'mx_slots': int(mx, 0)}
                         for group, index, mask, cx, mx in slots]
        report['applied_ap_rail_votes'] = None
    if stage == 'qmp-link':
        opening = re.search(r'^adreno: QMP negotiation: ([^,]+), AP link ack (\w+) channel ack (\w+), no payload sent$', text, re.M)
        closing = re.search(r'^adreno: QMP close: AP link ack (\w+), AP channel ack (\w+), remote channel (\w+) ack (\w+), link down ([01])$', text, re.M)
        report['qmp_open'] = None
        report['qmp_close'] = None
        if opening:
            report['qmp_open'] = {'outcome': opening[1], 'ap_link_ack': int(opening[2], 0),
                                  'ap_channel_ack': int(opening[3], 0), 'payload_sent': False}
        if closing:
            close = {name: int(value, 0) for name, value in zip(
                ('ap_link_ack', 'ap_channel_ack', 'remote_channel', 'remote_channel_ack'), closing.groups()[:4])}
            close['link_down'] = closing[5] == '1'
            close['all_reported_fields_down'] = close['link_down'] and all(v == 0xffff0000 for v in
                (close['ap_link_ack'], close['ap_channel_ack'], close['remote_channel'], close['remote_channel_ack']))
            report['qmp_close'] = close
        if opening and closing:
            report['verdict'] = 'qmp_close_complete' if close['all_reported_fields_down'] else 'qmp_close_incomplete'
        elif re.search(r'^adreno: QMP negotiation: (cannot map|unrecognized descriptor|descriptor busy or invalid)', text, re.M):
            report['verdict'] = 'qmp_open_refused'
    return report


def check_transport(transport, manifest, resident=b'', bootstrap_crc=None):
    sent = re.search(r"Sending '[^'\n]*/run\.xnup' .*OKAY", transport)
    require('board: cepheus' in transport and sent, 'Missing cepheus or staged XNUP in transport log')
    if manifest.get('camera_probe') != 'camera-live':
        require(re.search(r"Sending '[^'\n]*/flashboot\.apfs' .*OKAY", transport),
                'Missing staged flashboot.apfs in transport log')
        return

    # boot-ufs.py sends this RX2 bootstrap in 4 MiB pieces. A retry can
    # add CRC queries to the same log while resuming a verified prefix.
    image = manifest['files']['flashboot.apfs']
    require(manifest['stage'] == 'native-ca' and manifest.get('storage_write') is None and
            {'cam=5', 'cam_rear=1', 'ufs_write=0'} <= set(manifest['bootargs'].split()) and
            image['sha256'] == '650fe26913d7f53852de723d12b232a532f51b821bc7f66408657be27ddd94b2',
            'Unexpected RX2 camera bootstrap profile')
    reads = list(re.finditer(r"^Uploading '[^'\n]*/resident-crc\.txt' +OKAY", transport, re.M))
    parts = list(re.finditer(r"^Sending '[^'\n]*/piece' \((\d+) KB\) +OKAY", transport, re.M))
    size = image['bytes']
    block = 4 << 20
    require(len(reads) >= 2 and parts and
            reads[0].start() < parts[0].start() < parts[-1].end() < reads[-1].start() < sent.start() and
            [int(p[1]) * 1024 for p in parts] == [min(block, size - i) for i in range(0, size, block)],
            'Incomplete RX2 camera bootstrap transfer')
    crc = re.fullmatch(rb'ramdisk crc: (\d+) bytes at (?:0x)?[0-9a-fA-F]+\r?\n'
                       rb'ramdisk crc 0: (?:0x)?([0-9a-fA-F]{1,8})\r?\n?', resident.strip(b'\0'))
    require(crc and int(crc[1]) == size and int(crc[2], 16) == bootstrap_crc,
            'RX2 camera bootstrap size or CRC mismatch')


def summarize(run, kit, capture=None, *, timed_read_only=False):
    manifest = read_json(run / 'kit-manifest.json')
    stage = manifest['stage']
    require(isinstance(stage, str) and re.fullmatch(r'[a-z0-9-]+', stage), 'Invalid stage')
    kit = kit or run.parent.parent / ('cepheus-a640-' + stage)
    require(read_json(kit / 'manifest.json') == manifest, 'Kit differs from saved manifest')
    files = manifest['files']
    for name, expected in manifest.get('native_sources', {}).items():
        checked(kit / name, expected)
    boot_names = ('kernel.macho', 'root.apfs', 'cepheus-ufs-loader.img', 'flashboot.apfs',
                  'platform.bin', 'identity.bin', 'gpt-install.bin', 'ufs-install-proof.json', 'bootargs.txt')
    bootstrap_crc = None
    for name in boot_names:
        if name == 'flashboot.apfs' and manifest.get('camera_probe') == 'camera-live':
            bootstrap_crc = zlib.crc32(checked(kit / name, files[name]))
        else:
            checked(kit / name, files[name])
    proof = read_json(kit / 'ufs-install-proof.json')
    system_hash = manifest['system_sha256_from_ufs_install_proof']
    require(proof['partition'] == 'darwin' and proof['readback_matches'] is True and
            proof['gpt_unchanged_after_write'] is True and system_hash == proof['readback_sha256'] == proof['source_sha256'] and
            proof['readback_bytes'] == proof['source_bytes'], 'Invalid UFS installation readback proof')
    checked(run / 'gpt-current.bin', files['gpt-install.bin'])
    command = (run / 'bootargs.txt').read_text().strip()
    base = (kit / 'bootargs.txt').read_text().strip()
    require(base == manifest['bootargs'] and re.fullmatch(r'loader_return_after=\d+ epoch=\d+ ' + re.escape(base), command),
            'Boot arguments differ from the kit')
    payload = (run / 'run.xnup').read_bytes()
    entries = xnup_payloads(payload)
    for tag, name in [('kernel', 'kernel.macho'), ('ramdisk', 'root.apfs'), ('identity', 'identity.bin'), ('platform', 'platform.bin')]:
        require(record(entries[tag]) == files[name], f'XNUP and kit differ: {name}')
    require(entries['cmdline'] == command.encode() + b'\0', 'XNUP command line mismatch')
    capture_dir = run / (capture or ('complete' if (run / 'complete').is_dir() else 'live'))
    capture = read_json(capture_dir / 'capture.json')
    require(capture['finished_utc'] and capture['serial'] == 'xnuloader' and capture['errors'] == {}, 'Incomplete live USB capture')
    artifacts = capture['artifacts']
    data = {name: checked(capture_dir / name, artifacts[name]) for name in
            ('screen.raw', 'screen.png', 'geometry.txt', 'kernel.raw', 'kernel.log', 'result.txt')}
    screen = check_screen(data['screen.raw'], data['screen.png'], data['geometry.txt'].decode())
    log = data['kernel.log'].decode()
    require(log == data['kernel.raw'].replace(b'\0', b'').decode(errors='replace'), 'Raw and decoded logs differ')
    cmdlines = re.findall(r'^cmdline: (.+)$', log, re.M)
    require(len(cmdlines) == 1 and cmdlines[0].endswith(' ' + command), 'Kernel command line differs from XNUP')
    words = cmdlines[0].split()
    write_window = manifest.get('storage_write')
    watcher_registered = 'var_store: watching: the volume is saved when the run ends, and in between' in log
    renewals = re.findall(r'^adreno-native: lease op=4 result=(\d+) held=(\d+) cx=(\d+) mx=(\d+) blocked=(\d+) generation=([0-9a-f]+)$', log, re.M)
    if write_window is not None:
        require(write_window == {'first': 8 << 30, 'end': 12 << 30} and
                'its blocks 2097152..3145727 may be written this run' in log and
                (run / 'var-slots-before.json').is_file(), 'Missing evidence of the restricted var_store write window')
        if capture_dir.name == 'complete':
            require(watcher_registered, 'No var_store process is saving the data volume')
    if manifest.get('continuous_session') is True:
        return_options = [word for word in words if word.startswith('loader_return_after=')]
        timers = [int(word.split('=', 1)[1]) for word in return_options]
        input_options = sorted(word for word in words if word.startswith(('buttons=', 'touchscreen=')))
        valid_timed = (timed_read_only and stage == 'native-ca' and write_window is None and
                       input_options in (['buttons=0', 'touchscreen=0'], ['buttons=1', 'touchscreen=1']) and
                       len(timers) == 1 and 20 <= timers[0] <= 420)
        require((timers == [0] or valid_timed) and 'gpu_lease_renew=1' in words,
                'Missing the continuous Metal boot options')
    for expected in ('gpu=0', 'metal=1' if stage in ('native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca') else 'metal=0',
                     'ufs_write=1' if write_window else 'ufs_write=0', 'ufs=2', 'ufs_native=0', 'root_apfs=ufs_darwin'):
        require([w for w in words if w.startswith(expected.split('=')[0] + '=')] == [expected],
                f'Missing or conflicting boot option {expected}')
    require('-- the Darwin root volume on /dev/ufs_darwin as the root --' in log.splitlines() or
            (stage in ('native-cp', 'native-blit', 'native-render', 'native-compute') and
             re.search(r'adreno-native: mode=[2345] ufs-and-owner-verified=1 ', log)),
            'UFS root mount or terminal native CP UFS check missing in live log')
    loader_result = data['result.txt'].decode().splitlines()[0]
    require(loader_result.startswith('result: running '), f'Unexpected loader state: {loader_result}')
    resident = (run / 'resident-crc.txt').read_bytes() if bootstrap_crc is not None else b''
    check_transport((run / 'transport.log').read_text(), manifest, resident, bootstrap_crc)
    gpu_fence = None
    gpu_readback = None
    gpu_smoke_pointers = None
    if stage in ('native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca'):
        cp = re.search(r'A640 native (?:submit=(?P<cursor>[1-9]\d*) complete=(?P=cursor)|CP smoke) '
                       r'RPTR=(?P<rptr>[1-9]\d*) WPTR=(?P=rptr) fence=(?P<fence>0x[0-9a-f]+) '
                       r'expected=(?P<expected>0x[0-9a-f]+) marker=(?P<readback>0x[0-9a-f]+)', log)
        if cp:
            gpu_fence = {'observed': int(cp['fence'], 16), 'expected': int(cp['expected'], 16)}
            gpu_readback = cp['readback']
            gpu_smoke_pointers = {'rptr': int(cp['rptr']), 'wptr': int(cp['rptr'])}
    gpu_submissions = []
    for row in re.findall(r'^adreno-native: user fence=(\d+) observed=(\d+) RPTR=(\d+) WPTR=(\d+) fault=(0x[0-9a-f]+|0)(?: gpu_fsr=(0x[0-9a-f]+|0) gmu_fsr=(0x[0-9a-f]+|0) global=(0x[0-9a-f]+|0))?$', log, re.M):
        gpu_submissions.append(dict(zip(('fence', 'observed', 'rptr', 'wptr', 'cp_fault',
                                        'graphics_fsr', 'gmu_fsr', 'global_fault'),
                                       [int(v, 0) if v else None for v in row])))
    preview_mounts = sorted(set(re.findall(
        r'^CEPHEUS_RESOURCES (Ringtones|AlertTones) (?:verified=1 readonly=1 (?:leaf|union)=1 files=[1-9]\d*|already provided by System)$',
        log, re.M)))
    return {
        'schema_version': 1, 'evidence_verified': True, 'diagnostic': diagnostic(stage, log),
        'fence': gpu_fence, 'readback': gpu_readback, 'cp_pointers': gpu_smoke_pointers,
        'capture': capture_dir.name, 'captured_utc': capture['finished_utc'],
        'client_submissions': gpu_submissions,
        'screen': screen, 'artifacts': artifacts, 'loader_result': loader_result,
        'bootargs': command, 'kernel_cmdline': cmdlines[0], 'xnup': record(payload),
        'kit_boot_files': {name: files[name] for name in boot_names},
        'loader_hash_source': 'verified host kit image; no live loader image readback',
        'gpu_power': {'renewals': sum(r[0] == '0' and r[1] == '1' and r[4] == '0' for r in renewals),
                      'failed_renewals': sum(r[0] != '0' or r[1] != '1' or r[4] != '0' for r in renewals)},
        'audio': {'speaker_route_ready': 'sound: WHAT DARWIN PLAYS GOES TO THE SPEAKERS' in log,
                  'preview_mounts': preview_mounts,
                  'ringtone_previews_ready': 'Ringtones' in preview_mounts,
                  'amplifier_starts': len(re.findall(r'^cs35l41: STARTED ', log, re.M)),
                  'output_peak_pcm16': max((int(peak) for peak in re.findall(
                      r'^sound: what Darwin wrote while they were on peaked at \d+% of full scale \((\d+)\)',
                      log, re.M)), default=0),
                  'amplifier_fault': any(marker in log for marker in ('sound: THE AMPLIFIERS DID NOT START',
                      'sound: THE AMPLIFIERS ARE GIVEN UP ON', 'amplifier held in reset'))},
        'ufs': {'root': '/dev/ufs_darwin', 'system_sha256_from_install_readback': system_hash,
                'root_mount_verified': '-- the Darwin root volume on /dev/ufs_darwin as the root --' in log.splitlines(),
                'readback_bytes_at_install': proof['readback_bytes'], 'gpt_current_equals_install': True,
                'write_window': write_window, 'watcher_registered': watcher_registered},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--kit', type=Path, help='boot kit (default: build/cepheus-a640-STAGE)')
    parser.add_argument('--capture', help='verify this capture subdirectory of the evidence directory')
    parser.add_argument('--timed-read-only', action='store_true',
                        help='verify a timed read-only run staged from a continuous kit')
    args = parser.parse_args()
    if args.capture and not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]*', args.capture):
        parser.error('Expected a capture directory name')
    run = args.evidence.resolve()
    if not run.is_dir():
        parser.error(f'Evidence directory does not exist: {run}')
    try:
        report = summarize(run, args.kit, args.capture, timed_read_only=args.timed_read_only)
    except (ValueError, KeyError, OSError, TypeError, IndexError, struct.error, zlib.error) as exc:
        report = {'schema_version': 1, 'evidence_verified': False, 'error': str(exc),
                  'diagnostic': {'verdict': 'unverified'}, 'fence': None, 'readback': None}
    with tempfile.NamedTemporaryFile('w', dir=run, delete=False) as f:
        json.dump(report, f, indent=2)
        f.write('\n')
    os.replace(f.name, run / 'result.json')
    print(f"{run / 'result.json'}: {report['diagnostic']['verdict']}" + (f" ({report['error']})" if 'error' in report else ''))
    return 0 if report['evidence_verified'] and report['diagnostic']['verdict'] != 'inconclusive' else 1


if __name__ == '__main__':
    raise SystemExit(main())
