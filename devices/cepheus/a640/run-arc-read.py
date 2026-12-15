#!/usr/bin/env python3
"""Read ARC ACTIVE votes or verify the RX2 lease without changing rail levels."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import time
import zlib

from restore import CEPHEUS, digest, fastboot, getvar, ready, snapshot


def await_reset(out, label, timeout):
    start = time.monotonic()
    with (out / f'{label}-usb.log').open('x') as log:
        while time.monotonic() - start < timeout:
            devices = subprocess.check_output(['fastboot', 'devices'], text=True, timeout=5).splitlines()
            now = round(time.monotonic() - start, 3)
            log.write(f'{now}: {devices!r}\n')
            log.flush()
            if not any(line.split()[0] == 'xnuloader' for line in devices if line.strip()):
                return now
            time.sleep(0.5)
    raise TimeoutError(f'{label}: RX2 did not disappear after scheduled reset')


def darwin(out, label):
    path = out / f'{label}-darwin.bin'
    fastboot(out, 'xnuloader', 'oem', 'darwin-read', '0', '0', '1000')
    fastboot(out, 'xnuloader', 'get_staged', path)
    data = path.read_bytes()
    if len(data) != 4096 or data[32:36] != b'NXSB':
        raise ValueError('Expected the Darwin APFS container superblock')
    return digest(path)


def decode(raw):
    if len(raw) != 120 or struct.unpack_from('<2I', raw) != (0x52435241, 120):
        raise ValueError('Invalid ARC report')
    report = {}
    fields = ('outcome', 'addr', 'before_irq', 'before_cmd', 'before_control', 'before_wait',
              'status', 'cmd_status', 'irq', 'response', 'end_irq', 'end_control', 'end_enable', 'end_wait')
    outcomes = ('unread', 'refused', 'program', 'timeout', 'cleanup', 'read_ok')
    for n, (name, address) in enumerate((('cx', 0x30000), ('mx', 0x30010))):
        data = dict(zip(fields, struct.unpack_from('<14I', raw, 8 + n * 56)))
        state = data['outcome']
        if state >= len(outcomes) or (data['addr'] != (address if state else 0)):
            raise ValueError('ARC report does not match the requested addresses')
        data['outcome'] = outcomes[state]
        if state == 5 and (data['before_irq'] & 2 or not data['irq'] & 2 or data['status'] != 1 or
                           data['cmd_status'] & 0x10100 != 0x10100 or data['end_irq'] & 2 or
                           data['end_control'] or data['end_enable'] or data['before_wait'] != data['end_wait']):
            raise ValueError('ARC success reported without fresh completion and cleared TCS')
        if state != 5:
            data['response'] = None
        report[name] = data
    return report


def get_pair(out, label):
    fastboot(out, 'xnuloader', 'oem', 'arc-read')
    path = out / f'{label}.bin'
    fastboot(out, 'xnuloader', 'get_staged', path)
    return dict(arc=decode(path.read_bytes()), raw_sha256=digest(path))


def lease_sample(out, command, expected_op, label):
    fastboot(out, 'xnuloader', 'oem', command)
    path = out / f'{label}.bin'
    fastboot(out, 'xnuloader', 'get_staged', path)
    raw = path.read_bytes()
    if len(raw) != 160 or struct.unpack_from('<3I', raw) != (0x48435241, 160, expected_op):
        raise ValueError('Invalid GPU lease report')
    result, gate, cx, mx, blocked, elapsed = struct.unpack_from('<5IQ', raw, 12)
    phase = dict(result=result, gate=gate, gpu_request_indices=[cx, mx], blocked_legacy_sends=blocked,
                 elapsed_ms=elapsed, arc=decode(raw[40:]), raw_sha256=digest(path))
    print(label, phase, flush=True)
    return phase


def pair(phase):
    rails = phase['arc']
    if any(rails[rail]['outcome'] != 'read_ok' for rail in ('cx', 'mx')):
        raise ValueError('Fresh completion for both ARC READ commands is required')
    return [rails[rail]['response'] for rail in ('cx', 'mx')]


def smmu_snapshot(out, label, command='arc-vayu-smmu'):
    try:
        fastboot(out, 'xnuloader', 'oem', command)
    except subprocess.TimeoutExpired as error:
        with (out / 'loader.log').open('a') as log:
            log.write(f'fastboot -s xnuloader oem {command}\n')
            for output in (error.stdout, error.stderr):
                if output:
                    log.write(output.decode('utf-8', errors='replace'))
            log.write(f'\n{error}\n')
        raise
    path = out / f'{label}.bin'
    fastboot(out, 'xnuloader', 'get_staged', path)
    raw = path.read_bytes()
    header = struct.Struct('<25I')
    streams = struct.Struct('<2I')
    banks = struct.Struct('<2I')
    inventory_size = header.size + 255 * streams.size + 8 * banks.size
    context_size = inventory_size + 8 + 8 * banks.size
    mask_probe = struct.Struct('<5I')
    masks_size = context_size + mask_probe.size
    domain_size = masks_size + struct.calcsize('<16I')
    detach_size = domain_size + struct.calcsize('<5I')
    memory_size = detach_size + struct.calcsize('<10I')
    tcm_size = memory_size + struct.calcsize('<15I')
    boot_size = tcm_size + struct.calcsize('<27I')
    hidden_size = boot_size + struct.calcsize('<6I')
    bw_size = hidden_size + struct.calcsize('<10I')
    gx_size = bw_size + struct.calcsize('<27I')
    slumber_size = gx_size + struct.calcsize('<4I')
    zap_size = slumber_size + struct.calcsize('<16I')
    cp_size = zap_size + struct.calcsize('<19I')
    zap_v2_size = zap_size + struct.calcsize('<5I')
    cp_v2_size = zap_v2_size + struct.calcsize('<19I')
    zap_v3_size = zap_v2_size + struct.calcsize('<3I')
    cp_v3_size = zap_v3_size + struct.calcsize('<19I')
    zap_v4_size = zap_v3_size + struct.calcsize('<2I')
    cp_v4_size = zap_v4_size + struct.calcsize('<19I')
    if len(raw) not in (inventory_size, inventory_size + 8, context_size, masks_size, domain_size,
                        detach_size, memory_size, tcm_size, boot_size, hidden_size, bw_size,
                        gx_size, slumber_size, zap_size, cp_size, zap_v2_size, cp_v2_size,
                        zap_v3_size, cp_v3_size, zap_v4_size, cp_v4_size):
        raise ValueError('Invalid KGSL SMMU report size')
    (magic, size, stage, restored, *words) = header.unpack_from(raw)
    page, cb_base, groups, contexts = words[17:]
    if (magic, size) != (0x554d4d53, len(raw)) or groups > 255:
        raise ValueError('Invalid KGSL SMMU report header')
    report = dict(stage=stage, restored=restored, clocks_before=words[:3], clocks_on=words[3:6],
                  clocks_after=words[6:9], ahb_hz=words[9], id=words[10:14], scr0=words[14],
                  sfsr=words[15], sgfsynr1=words[16], raw_sha256=digest(path))
    if len(raw) > inventory_size:
        status, register = struct.unpack_from('<2I', raw, inventory_size)
        report.update(worker_status=status, worker_register=f'0x{register:08x}' if register else None)
    if len(raw) >= masks_size:
        report['smr0_probe'] = dict(zip(('state', 'before', 'sid_read', 'mask_read', 'after'),
                                        mask_probe.unpack_from(raw, context_size)))
    if len(raw) >= domain_size:
        names = ('phase', 'rollback', 'sme', 'bank', 'asid', 'page_low', 'page_high',
                 'smr_read', 's2cr_read', 'sctlr_read', 'fsr_read', 'ttbr_low', 'ttbr_high',
                 'failed_register', 'expected', 'observed')
        report['domain_probe'] = dict(zip(names, struct.unpack_from('<16I', raw, masks_size)))
        if len(raw) >= detach_size:
            names = ('match_removed', 'fault_route', 'context_restored', 's2cr_detached', 'sctlr_detached')
            report['domain_probe'].update(zip(names, struct.unpack_from('<5I', raw, domain_size)))
    if len(raw) >= memory_size:
        phase, pages, table_crc, *crc = struct.unpack_from('<10I', raw, detach_size)
        report['gmu_memory'] = dict(phase=phase, pages=pages, table_crc=table_crc, region_crc=crc[:5],
                                    ufs_before=crc[5], ufs_while=crc[6])
    if len(raw) >= tcm_size:
        names = ('phase', 'hz', 'reset', 'fw', 'hfi', 'fence', 'rscc', 'ao_moved', 'changed',
                 'verified', 'restored', 'clock_restored', 'first_bad', 'expected', 'observed')
        report['gmu_tcm'] = dict(zip(names, struct.unpack_from('<15I', raw, memory_size)))
    if len(raw) >= boot_size:
        names = ('phase', 'mismatch_register', 'expected', 'observed', 'cmd_db',
                 'gfx_rail', 'cx_rail', 'mx_rail', 'xo_rail', 'rscc_status', 'pdc_before', 'pdc_programmed',
                 'fw', 'hfi', 'version', 'irq', 'fsr', 'gfsr', 'cm3_reset', 'ao_irq',
                 'request', 'ack', 'echo', 'verdict', 'msg_write', 'ddr_axi', 'reset_confirmed')
        report['gmu_boot'] = dict(zip(names, struct.unpack_from('<27I', raw, tcm_size)))
        if len(raw) >= hidden_size:
            report['gmu_boot']['rscc_hidden'] = list(struct.unpack_from('<6I', raw, boot_size))
    if len(raw) >= bw_size:
        names = ('phase', 'request', 'ack', 'echo', 'verdict', 'msg_write', 'sh0', 'mc0', 'acv', 'cn0')
        report['gmu_bw'] = dict(zip(names, struct.unpack_from('<10I', raw, hidden_size)))
    if len(raw) >= gx_size:
        names = ('phase', 'hz', 'gdscr_before', 'status_before', 'gdscr_after', 'status_after', 'rpmh_after',
                 'oob_sent', 'oob_irq', 'oob_release', 'gdscr_release', 'status_release', 'off_confirmed',
                 'rbbm', 'rbbm_irq')
        values = struct.unpack_from('<27I', raw, bw_size)
        report['gpu_gx'] = dict(zip(names, values[:15]))
        report['gpu_gx'].update(ack=list(values[15:19]), echo=list(values[19:23]), verdict=list(values[23:]))
        if len(raw) >= slumber_size:
            names = ('slumber_ack', 'slumber_echo', 'slumber_verdict', 'busy_after')
            report['gpu_gx'].update(zip(names, struct.unpack_from('<4I', raw, gx_size)))
    if len(raw) >= zap_size:
        phase, worker, memory_type, metadata, *values = struct.unpack_from('<16I', raw, slumber_size)
        report['gpu_zap'] = dict(phase=phase, worker=worker, memory_type=memory_type, metadata=metadata,
                                 status=values[:3], calls=values[3:6],
                                 answer=[lo | hi << 32 for lo, hi in zip(values[6:9], values[9:])])
    if len(raw) in (zap_v2_size, cp_v2_size, zap_v3_size, cp_v3_size, zap_v4_size, cp_v4_size):
        high, bounds, affinity, alloc32, alloc36 = struct.unpack_from('<5I', raw, zap_size)
        report['gpu_zap']['metadata'] |= high << 32
        report['gpu_zap'].update(map_bounds=bounds, affinity=affinity, alloc32=alloc32, alloc36=alloc36)
    if len(raw) in (zap_v3_size, cp_v3_size, zap_v4_size, cp_v4_size):
        esr, far, elr = struct.unpack_from('<3I', raw, zap_v2_size)
        report['gpu_zap'].update(esr=esr, far=far, elr=elr)
    if len(raw) in (zap_v4_size, cp_v4_size):
        far_hi, elr_hi = struct.unpack_from('<2I', raw, zap_v3_size)
        report['gpu_zap']['far'] |= far_hi << 32
        report['gpu_zap']['elr'] |= elr_hi << 32
    if len(raw) in (cp_size, cp_v2_size, cp_v3_size, cp_v4_size):
        names = ('phase', 'sqe', 'submitted', 'completed', 'init_rptr', 'zap_rptr', 'rptr', 'wptr',
                 'status', 'irq', 'fault', 'cp_irq', 'protect', 'fsr', 'gmufsr', 'gfsr',
                 'expected_fence', 'fence', 'marker')
        report['gpu_cp'] = dict(zip(names, struct.unpack_from('<19I', raw, len(raw) - struct.calcsize('<19I'))))
    if stage < 4:
        return report
    if stage == 5 and len(raw) < context_size:
        raise ValueError('Invalid KGSL SMMU context report size')
    if not 1 <= contexts <= 8 or not groups or cb_base + contexts * page > 0x10000:
        raise ValueError('Invalid KGSL SMMU aperture geometry')
    extended = bool(report['scr0'] & 8)
    if extended and not report['id'][0] & 0x100:
        raise ValueError('KGSL SMMU reports EXID mode without EXID support')
    limit = 0xffff if extended else 0x7fff
    report.update(page_bytes=page, cb_base=cb_base, streams=[], banks=[])
    for i in range(groups):
        smr, s2cr = streams.unpack_from(raw, header.size + i * streams.size)
        valid = bool((s2cr & 0x400) if extended else (smr & 0x80000000))
        sid, mask = smr & limit, (smr >> 16) & limit
        kind, bank = (s2cr >> 16) & 3, s2cr & 0xff
        overlaps_gmu = valid and ((sid ^ 5) & ~(mask | 0x400)) == 0
        report['streams'].append(dict(index=i, smr=smr, s2cr=s2cr, valid=valid, sid=sid, mask=mask,
                                      kind=kind, bank=bank, overlaps_gmu=overlaps_gmu))
    for i in range(contexts):
        cbar, cba2r = banks.unpack_from(raw, header.size + 255 * streams.size + i * banks.size)
        bank = dict(index=i, cbar=cbar, cba2r=cba2r)
        if stage == 5:
            sctlr, fsr = banks.unpack_from(raw, inventory_size + 8 + i * banks.size)
            bank.update(sctlr=sctlr, fsr=fsr, translation_enabled=bool(sctlr & 1))
        report['banks'].append(bank)
    return report


def gmu_attachment_verified(snapshot):
    probe = snapshot['domain_probe']
    root = probe['page_low'] | probe['page_high'] << 32
    ttbr = probe['ttbr_low'] | probe['ttbr_high'] << 32
    return (probe['phase'] == 4 and 0 < root < (1 << 36) and root % 4096 == 0 and
            probe['sme'] == 1 and 1 <= probe['bank'] < len(snapshot['banks']) and
            probe['asid'] == probe['bank'] + 1 and ttbr == (root | probe['asid'] << 48) and
            probe['smr_read'] == 0x84000005 and probe['s2cr_read'] & 0x030300ff == probe['bank'] and
            probe['sctlr_read'] & 0x1f7 == 0x27 and probe['fsr_read'] & 0xc00001fe == 0)


def verify_gmu_memory(out, sample):
    memory = sample['gmu_memory']
    if memory['phase'] != 2 or memory['pages'] != 134 or not gmu_attachment_verified(sample):
        return False
    probe = sample['domain_probe']
    pa = probe['page_low'] | probe['page_high'] << 32
    tables = bytearray(5 * 4096)
    for table, index, target in ((0, 0, 1), (0, 1, 2), (1, 0, 3), (2, 256, 4)):
        struct.pack_into('<Q', tables, table * 4096 + index * 8, (pa + target * 4096) | 3)
    regions = [(0x4000, 60), (0x44000, 60), (0x60000000, 1), (0x60002000, 4), (0x60006000, 4)]
    physical_page = 5
    for iova, pages in regions:
        table = 4 if iova >= 0x60000000 else 3
        for i in range(pages):
            index = ((iova // 4096) + i) % 512
            struct.pack_into('<Q', tables, table * 4096 + index * 8, (pa + physical_page * 4096) | 0xe03)
            physical_page += 1
    firmware_file = CEPHEUS.parents[1] / 'build/cepheus-a640-stock/firmware/a640_gmu.bin'
    if digest(firmware_file) != '3ff0c02708bbe78641db887fa62f3a7f9337934d0c2ce0b961ef7c43172591d2':
        raise ValueError('Stock cepheus GMU image differs')
    firmware = firmware_file.read_bytes()
    images = [bytearray(n * 4096) for _, n in regions]
    offset = 0
    while offset < len(firmware):
        address, size = struct.unpack_from('<2I', firmware, offset)
        offset += 16
        for i, (iova, pages) in enumerate(regions[:2]):
            if iova <= address < address + size <= iova + pages * 4096:
                images[i][address - iova:address - iova + size] = firmware[offset:offset + size]
        offset += size
    hfi = images[4]
    struct.pack_into('<6I', hfi, 0, 0, 210, 6, 12, 3, 3)
    for i, priority in enumerate((10, 10, 40)):
        struct.pack_into('<12I', hfi, (6 + 12 * i) * 4,
                         1, 0x60006350 + i * 4096, i | priority << 8, 1024, 0, 0, 1, 1, 1, 0, 0, 0)
    ufs = zlib.crc32((out / 'before-darwin.bin').read_bytes())
    return (physical_page == memory['pages'] and memory['table_crc'] == zlib.crc32(tables) and
            memory['region_crc'] == [zlib.crc32(i) for i in images] and
            memory['ufs_before'] == memory['ufs_while'] == ufs)


def check_smmu_worker(out, report, sample):
    timed_out = sample.get('worker_status') == 3
    state_changed = sample.get('smr0_probe', {}).get('state') == 3
    domain_unrestored = sample.get('domain_probe', {}).get('phase') and not sample['restored']
    if not (timed_out or state_changed or domain_unrestored):
        return
    try:
        subprocess.run([sys.executable, CEPHEUS / 'capture-live.py', out / 'smmu-stall-live'], check=True)
    except (OSError, subprocess.SubprocessError) as error:
        report['stall_capture_error'] = str(error)
    report['reset_after_smmu_stall_seconds'] = await_reset(out, 'smmu-recovery', 22)
    if timed_out:
        raise ValueError(f"Secondary CPU timed out at {sample['worker_register']}")
    if domain_unrestored:
        probe = sample['domain_probe']
        raise ValueError(f"KGSL detach did not restore the pre-test state (phase {probe['phase']}, "
                         f"register {probe['failed_register']:#010x})")
    raise ValueError('KGSL register state did not match the pre-test snapshot')


def finish_gmu_boot(out, report, sample):
    boot = sample['gmu_boot']
    report['verified_gmu_cold_boot'] = (report['verified_gmu_memory'] and sample['gmu_tcm']['verified'] == 5464 and
                                        boot['phase'] >= 5 and boot['fw'] == 0xbabeface and
                                        boot['fsr'] & 0xc00001fe == 0 and not boot['gfsr'])
    report['verified_hfi_ready'] = (report['verified_gmu_cold_boot'] and boot['phase'] >= 6 and
                                    boot['hfi'] & 1 != 0 and boot['version'] == 0x20000001)
    ack_length = (boot['ack'] >> 8) & 0xff
    report['verified_hfi_ack'] = (
        report['verified_hfi_ready'] and boot['phase'] == 8 and boot['request'] == boot['echo'] == 0x00103b04 and
        (boot['ack'] >> 16) & 0xf == 1 and 3 <= ack_length <= 19 and
        (ack_length + 3) & ~3 == boot['msg_write'] and not boot['verdict'])
    if sample.get('gmu_bw', {}).get('request'):
        bw = sample['gmu_bw']
        bw_length = (bw['ack'] >> 8) & 0xff
        report['verified_hfi_bw_ack'] = (
            report['verified_hfi_ack'] and bw['phase'] == 2 and bw['request'] == bw['echo'] == 0x0020a003 and
            bw['ack'] & 0xf00ff == 0x10003 and 3 <= bw_length <= 19 and
            ((bw_length + 3) & ~3) == (bw['msg_write'] - boot['msg_write']) % 1024 and not bw['verdict'] and
            [bw[k] for k in ('sh0', 'mc0', 'acv', 'cn0')] == [0x5003c, 0x50000, 0x5000c, 0x500a8])
    if sample.get('gpu_gx', {}).get('phase'):
        gx = sample['gpu_gx']
        report['verified_gpu_gx'] = (
            report.get('verified_hfi_bw_ack') and gx['phase'] == 6 and 247000000 <= gx['hz'] <= 267000000 and
            gx['gdscr_before'] & 0x80000000 == 0 and gx['gdscr_after'] & 0x80000000 != 0 and
            gx['status_after'] & 0xc0 == 0 and gx['oob_irq'] & 0x80000000 != 0 and
            gx['rbbm'] != 0xffffffff and gx['rbbm_irq'] != 0xffffffff and
            gx['echo'] == [0x0030040b, 0x0040020e, 0x0050041e, 0x0060010a] and not any(gx['verdict']) and
            [a & 0xf00ff for a in gx['ack']] == [0x1000b, 0x1000e, 0x1001e, 0x1000a])
        if 'slumber_ack' in gx:
            slumber_length = (gx['slumber_ack'] >> 8) & 0xff
            report['verified_gpu_slumber_ack'] = (
                report['verified_gpu_gx'] and gx['oob_release'] == 1 and
                gx['slumber_ack'] & 0xf00ff == 0x10021 and 3 <= slumber_length <= 19 and
                gx['slumber_echo'] == 0x00700321 and gx['slumber_verdict'] == 0)
            report['verified_gpu_gx_off'] = (
                report['verified_gpu_slumber_ack'] and gx['off_confirmed'] == 1 and
                gx['gdscr_release'] & 0x80000000 == 0 and gx['status_release'] != 0xffffffff and
                gx['status_release'] & 0xc0 == 0xc0 and gx['busy_after'] & (1 << 23) == 0)
    if 'gpu_zap' in sample:
        zap = sample['gpu_zap']
        report['verified_gpu_zap'] = (
            report.get('verified_gpu_gx') and zap['phase'] == 4 and zap['worker'] == 1 and
            zap['memory_type'] in (0, 0x100) and zap['metadata'] != 0 and zap['metadata'] & 0xfff == 0 and
            all(1 <= n <= 100 for n in zap['calls']) and not any(zap['status'] + zap['answer']))
    if 'gpu_cp' in sample:
        cp = sample['gpu_cp']
        report['verified_gpu_cp'] = (
            report['verified_gpu_zap'] and cp['phase'] == 6 and cp['sqe'] == 0x016ee190 and
            cp['init_rptr'] == 9 and cp['zap_rptr'] == 11 and
            cp['rptr'] == cp['wptr'] == cp['submitted'] == cp['completed'] == 20 and
            cp['fence'] == cp['expected_fence'] != 0 and cp['marker'] == 0x600dc0de and
            cp['status'] & ~1 == 0 and not any(cp[k] for k in ('fault', 'protect', 'gfsr')) and
            (cp['fsr'] | cp['gmufsr']) & 0xc00001fe == 0 and cp['irq'] & 0x13800282 == 0)
        if report['verified_gpu_cp']:
            report.update(submission={'rptr_before': 11, 'rptr': cp['rptr'], 'wptr': cp['wptr']},
                          fence=cp['fence'], readback=f"0x{cp['marker']:08x}")
    try:
        report['terminal_usb'] = getvar(out, 'xnuloader', 'usb')
        report['terminal_darwin_sha256'] = darwin(out, 'terminal')
        report['verified_terminal_ufs'] = report['terminal_darwin_sha256'] == report['before_darwin_sha256']
        subprocess.run([sys.executable, CEPHEUS / 'capture-live.py', out / 'gmu-live'], check=True)
    except (ValueError, OSError, RuntimeError, subprocess.SubprocessError) as error:
        report['boot_capture_error'] = str(error)
    report['reset_after_gmu_boot_seconds'] = await_reset(out, 'gmu-recovery', 22)


def verify_lease(out, report, clock=False, smmu=False, smmu_clocks=False,
                 smmu_smr=False, smmu_domain=False, gmu_memory=False, gmu_tcm=False, gmu_boot=False, gmu_bw=False, gpu_gx=False):
    report['baseline'] = get_pair(out, 'lease-baseline')
    initial = pair(report['baseline'])
    if any(not 2 <= index <= 7 for index in initial):
        raise ValueError('Inherited ARC floors do not cover the GPU request')
    phases = report['lease'] = {}
    phases['acquired'] = lease_sample(out, 'arc-hold', 1, 'lease-acquired')
    acquiring = phases['acquired']
    if acquiring['result'] or acquiring['gpu_request_indices'] != [2, 2] or acquiring['gate'] != 1:
        raise ValueError('GPU floor was not acquired')
    try:
        if smmu or smmu_clocks:
            report['vayu_smmu_clocks'] = clocks = smmu_snapshot(out, 'vayu-smmu-clocks', 'arc-vayu-smmu-clocks')
            check_smmu_worker(out, report, clocks)
            report['verified_vayu_smmu_clocks'] = (
                clocks['stage'] == 2 and clocks['restored'] == 1 and clocks['ahb_hz'] >= 1000000)
            if 'worker_status' in clocks:
                report['verified_vayu_smmu_worker'] = clocks['worker_status'] == 1
            if not report['verified_vayu_smmu_clocks']:
                raise ValueError('KGSL clocks did not confirm a live AHB and restoration')
        if smmu:
            if not report.get('verified_vayu_smmu_worker'):
                raise ValueError('KGSL inventory requires an offline core with calibrated MMIO access')
            report['vayu_smmu'] = snapshots = []
            for n in (1, 2):
                command = 'arc-vayu-smmu'
                if n == 2 and smmu_domain:
                    command = 'arc-vayu-smmu-domain'
                if n == 2 and gmu_memory:
                    command = 'arc-vayu-gmu-tcm' if gmu_tcm else 'arc-vayu-gmu-memory'
                    if gmu_boot:
                        command = 'arc-vayu-gmu-bw' if gmu_bw else 'arc-vayu-gmu-boot'
                    if gpu_gx:
                        command = 'arc-vayu-gpu-gx'
                if n == 2 and smmu_smr:
                    command = 'arc-vayu-smmu-smr'
                sample = smmu_snapshot(out, f'vayu-smmu-{n}', command)
                snapshots.append(sample)
                if smmu_domain and n == 2:
                    report['verified_gmu_attachment'] = gmu_attachment_verified(sample)
                if gmu_memory and n == 2:
                    report['verified_gmu_memory'] = verify_gmu_memory(out, sample)
                if gmu_tcm and n == 2:
                    tcm = sample['gmu_tcm']
                    report['verified_stock_tcm'] = (
                        report['verified_gmu_memory'] and tcm['phase'] == 5 and tcm['reset'] == 1 and
                        196000000 <= tcm['hz'] <= 204000000 and tcm['verified'] == tcm['restored'] == 5464 and
                        tcm['clock_restored'] == tcm['ao_moved'] == 1 and
                        not any(tcm[k] for k in ('fw', 'hfi', 'fence', 'rscc', 'first_bad')))
                    report['verified_stock_tcm_write_transition'] = report['verified_stock_tcm'] and tcm['changed'] > 0
                if gmu_boot and n == 2 and sample.get('gmu_boot', {}).get('phase') and not sample['restored']:
                    finish_gmu_boot(out, report, sample)
                    return
                check_smmu_worker(out, report, sample)
                if sample['stage'] < 4 or not sample['restored']:
                    break
        if clock:
            fastboot(out, 'xnuloader', 'oem', 'arc-vayu-clock')
            path = out / 'vayu-clock.bin'
            fastboot(out, 'xnuloader', 'get_staged', path)
            values = struct.unpack('<5I', path.read_bytes())
            report['vayu_clock'] = dict(zip(('stage', 'xo_hz', 'gmu_hz', 'config', 'restored'), values))
            print('vayu clock:', report['vayu_clock'], flush=True)
        for n in range(1, 4):
            time.sleep(2)
            phase = phases[f'held-{n}'] = lease_sample(out, 'arc-held', 2, f'lease-held-{n}')
            if (phase['result'] or phase['gate'] != 1 or phase['gpu_request_indices'] != [2, 2] or
                    phase['blocked_legacy_sends'] or pair(phase) != initial):
                raise ValueError('The active lease did not preserve both votes')
            phase['usb'] = getvar(out, 'xnuloader', 'usb')
            phase['darwin_sha256'] = darwin(out, f'held-{n}')
            if phase['darwin_sha256'] != report['before_darwin_sha256']:
                raise ValueError('Darwin superblock changed while holding the GPU request')
        subprocess.run([sys.executable, CEPHEUS / 'capture-live.py', out / 'held-live'], check=True)
    finally:
        probe_error = sys.exc_info()[1]
        try:
            if 'reset_after_smmu_stall_seconds' not in report and 'reset_after_gmu_boot_seconds' not in report:
                phases['released'] = lease_sample(out, 'arc-release', 3, 'lease-released')
        except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as error:
            report['release_error'] = str(error)
            if probe_error is None:
                raise
    release = phases['released']
    if (release['result'] or release['gate'] or release['gpu_request_indices'] != [0, 0] or
            release['blocked_legacy_sends'] or pair(release) != initial):
        raise ValueError('Release did not confirm the inherited pair')
    release['usb'] = getvar(out, 'xnuloader', 'usb')
    release['darwin_sha256'] = darwin(out, 'released')
    if release['darwin_sha256'] != report['before_darwin_sha256']:
        raise ValueError('Darwin superblock changed after release')
    report['verified_no_write_lease'] = True
    if smmu:
        state = 0x80000001
        stable_fields = ('stage', 'id', 'scr0', 'sfsr', 'sgfsynr1', 'page_bytes', 'cb_base', 'streams', 'banks')
        report['verified_vayu_smmu'] = (len(snapshots) == 2 and
            all(s['stage'] in (4, 5) and s['restored'] == 1 and s['ahb_hz'] >= 1000000 and
                all(v & state == 1 for v in s['clocks_on'][:2]) and s['clocks_on'][2] & 1 and
                [v & state for v in s['clocks_before']] == [v & state for v in s['clocks_after']]
                for s in snapshots) and all(snapshots[0][k] == snapshots[1][k] for k in stable_fields))
        if not report['verified_vayu_smmu']:
            raise ValueError('KGSL SMMU inventory or clock restoration was not repeatable')
        report['verified_vayu_smmu_contexts'] = all(s['stage'] == 5 for s in snapshots)
        if smmu_smr:
            probe = snapshots[-1]['smr0_probe']
            report['verified_smr0_fields'] = probe == dict(state=1, before=0, sid_read=5, mask_read=0x04000000,
                                                          after=0)
        if smmu_domain:
            report['verified_gmu_domain'] = (report['verified_gmu_attachment'] and
                                             snapshots[-1]['domain_probe']['rollback'] == 1)
    if clock:
        measured = report['vayu_clock']
        report['verified_vayu_clock'] = (measured['stage'] == 5 and measured['restored'] == 1 and
            measured['config'] & 0x371f == 0x602 and 196000000 <= measured['gmu_hz'] <= 204000000)
        if not report['verified_vayu_clock']:
            raise ValueError('The GMU clock trial did not confirm 200 MHz and restoration')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('sha256')
    parser.add_argument('out', type=Path)
    parser.add_argument('--hold', action='store_true', help='verify the lease on existing GPU floors in RX2')
    parser.add_argument('--clock', action='store_true', help='exercise and restore the vayu GMU clock during --hold')
    kgsl = parser.add_mutually_exclusive_group()
    kgsl.add_argument('--smmu', action='store_true', help='read KGSL stream/context state during --hold')
    kgsl.add_argument('--smmu-clocks', action='store_true', help='measure KGSL AHB without accessing SMMU registers')
    kgsl.add_argument('--smmu-smr', action='store_true', help='exercise ID/mask in an invalid KGSL SMR and restore it')
    kgsl.add_argument('--smmu-domain', action='store_true', help='attach and detach an empty GMU stage-1 domain')
    kgsl.add_argument('--gmu-memory', action='store_true', help='stage stock cache buffers and HFI in a GMU domain')
    kgsl.add_argument('--gmu-tcm', action='store_true', help='stage and restore stock TCM while CM3 stays in reset')
    kgsl.add_argument('--gmu-boot', action='store_true', help='cold-start GMU and send one PERF_TABLE before PSCI reset')
    kgsl.add_argument('--gmu-bw', action='store_true', help='cold-start GMU and verify PERF_TABLE and BW_TABLE ACKs')
    kgsl.add_argument('--gpu-gx', action='store_true', help='power up A640 GX at its first active operating point')
    args = parser.parse_args()
    gmu_bw = args.gmu_bw or args.gpu_gx
    gmu_boot = args.gmu_boot or gmu_bw
    gmu_memory = args.gmu_memory or args.gmu_tcm or gmu_boot
    kgsl_inventory = args.smmu or args.smmu_smr or args.smmu_domain or gmu_memory
    if (args.clock or kgsl_inventory or args.smmu_clocks) and not args.hold:
        parser.error('clock and KGSL diagnostics require --hold')
    if digest(args.image) != args.sha256:
        parser.error('Arc diagnostic loader SHA-256 differs')
    out = args.out.resolve()
    out.mkdir()
    kit, proof = snapshot(out)
    (kit / 'cepheus-ufs-loader.img').write_bytes(args.image.read_bytes())
    report = dict(loader_sha256=args.sha256, phases=[], system_sha256_from_install_readback=proof['readback_sha256'],
                  submission=None, fence=None, readback=None)

    def stock(name, end=False):
        argv = [sys.executable, CEPHEUS / 'a640/to-stock-fastboot.py', out / name]
        if end:
            argv.append('--end-session')
        subprocess.run(argv, check=True)

    try:
        stock('before-reset-test.log', end=True)
        ready(out, kit, proof, False)
        if not args.hold:
            report['psci_reset_test'] = fastboot(out, 'xnuloader', 'oem', 'arc-reset-test').strip()
            report['psci_rx2_disappeared_seconds'] = await_reset(out, 'calibration', 12)
            stock('after-reset-test.log')
            ready(out, kit, proof, False)
        fastboot(out, 'xnuloader', 'oem', 'gpt', '0')
        gpt = out / 'gpt-current.bin'
        fastboot(out, 'xnuloader', 'get_staged', gpt)
        report['gpt_sha256'] = digest(gpt)
        if report['gpt_sha256'] != digest(kit / 'gpt-install.bin'):
            raise ValueError('GPT differs from the verified UFS install')
        report['before_darwin_sha256'] = darwin(out, 'before')
        if kgsl_inventory or args.smmu_clocks:
            report['before_usb'] = getvar(out, 'xnuloader', 'usb')
            subprocess.run([sys.executable, CEPHEUS / 'capture-live.py', out / 'before-live'], check=True)
        if args.hold:
            verify_lease(out, report, args.clock, kgsl_inventory, args.smmu_clocks, args.smmu_smr,
                         args.smmu_domain or gmu_memory, gmu_memory, args.gmu_tcm, gmu_boot, gmu_bw, args.gpu_gx)
            return

        for n in range(1, 3):
            phase = get_pair(out, f'arc-{n}')
            report['phases'].append(phase)
            print(phase, flush=True)
            phase['usb'] = getvar(out, 'xnuloader', 'usb')
            phase['darwin_sha256'] = darwin(out, f'after-{n}')
            if phase['darwin_sha256'] != report['before_darwin_sha256']:
                raise ValueError('Darwin superblock changed across ARC read')
            if any(value['outcome'] in ('program', 'timeout', 'cleanup') for value in phase['arc'].values()):
                report['reset_after_ambiguity_seconds'] = await_reset(out, 'arc-recovery', 22)
                break
            if any(value['outcome'] != 'read_ok' for value in phase['arc'].values()):
                break
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as error:
        report['error'] = str(error)
        raise
    finally:
        (out / 'result.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
