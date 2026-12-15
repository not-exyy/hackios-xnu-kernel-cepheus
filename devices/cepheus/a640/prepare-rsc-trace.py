#!/usr/bin/env python3
"""Add DRV2 trace hooks to isolated RO U-Boot and RX2 source copies."""
import argparse
import hashlib
from pathlib import Path
import shutil
import struct


def edit(path, old, new):
    source = path.read_text()
    if source.count(old) != 1:
        raise ValueError(f'{path}: expected a unique trace hook')
    path.write_text(source.replace(old, new, 1))


def uboot(src, here, preflight=False, lease=False):
    shutil.copyfile(here / 'rsc-trace.h', src / 'include/cepheus-rsc-trace.h')
    drivers = src / 'drivers/soc/qcom'
    shutil.copyfile(here / 'rsc-trace-uboot.h', drivers / 'cepheus-rsc-trace-impl.h')
    rsc = drivers / 'rpmh-rsc.c'
    edit(rsc, 'static inline void __iomem *\ntcs_reg_addr',
         '#include "cepheus-rsc-trace-impl.h"\n\nstatic inline void __iomem *\ntcs_reg_addr')
    edit(rsc, '\ttcs = get_tcs_for_msg(drv, msg);',
         '\tbool trace = (uintptr_t)drv->base == CEPHEUS_DRV2_BASE && drv->id == 2;\n'
         '\tif (trace)\n\t\trsc_trace->send_calls++;\n'
         '\ttcs = get_tcs_for_msg(drv, msg);')
    edit(rsc, '\t__tcs_buffer_write(drv, tcs_id, 0, msg);\n\t__tcs_set_trigger(drv, tcs_id, true);',
         '\tif (trace)\n\t\tcepheus_rsc_sample(RSC_SEND);\n'
         '\t__tcs_buffer_write(drv, tcs_id, 0, msg);\n'
         '\tif (trace)\n\t\trsc_trace->triggers++;\n'
         '\t__tcs_set_trigger(drv, tcs_id, true);')
    edit(rsc, 'static const struct udevice_id qcom_rpmh_ids[] = {',
         'static int rpmh_rsc_traced_probe(struct udevice *dev)\n{\n'
         '\tif (dev_read_addr_name(dev, "drv-2") == CEPHEUS_DRV2_BASE) {\n'
         '\t\trsc_trace->probes++;\n\t\tcepheus_rsc_sample(RSC_PROBE);\n\t}\n'
         '\treturn rpmh_rsc_probe(dev);\n}\n\n'
         'static const struct udevice_id qcom_rpmh_ids[] = {')
    edit(rsc, '\t.probe\t\t= rpmh_rsc_probe,', '\t.probe\t\t= rpmh_rsc_traced_probe,')
    board = src / 'arch/arm/mach-snapdragon/board.c'
    edit(board, 'int board_init(void)\n{\n\tshow_psci_version();',
         '#include <cepheus-rsc-trace.h>\n'
         'void cepheus_rsc_sample(enum cepheus_rsc_point point);\n\n'
         'int board_init(void)\n{\n\tcepheus_rsc_sample(RSC_BOARD);\n\tshow_psci_version();')
    usb = src / 'lib/efi_loader/efi_qcom_usb.c'
    edit(usb, 'efi_status_t efi_qcom_usb_register(void)\n{\n\tefi_handle_t handle = NULL;\n',
         'efi_status_t cepheus_rsc_publish(void);\n\n'
         'efi_status_t efi_qcom_usb_register(void)\n{\n\tefi_handle_t handle = NULL;\n'
         '\tefi_status_t status = cepheus_rsc_publish();\n'
         '\tif (status != EFI_SUCCESS)\n\t\treturn status;\n')
    if preflight:
        edit(rsc, '#include "cepheus-rsc-trace-impl.h"',
             '#define CEPHEUS_RSC_PREFLIGHT 1\n#include "cepheus-rsc-trace-impl.h"')
        edit(rsc, '\ttcs = get_tcs_for_msg(drv, msg);',
             '\tif (rsc_preflight) {\n'
             '\t\trsc_trace->preflight_calls++;\n'
             '\t\tif (trace && msg->is_read && msg->num_cmds == 1 &&\n'
             '\t\t    rsc_trace->preflight_expected_addr &&\n'
             '\t\t    msg->cmds[0].addr == rsc_trace->preflight_expected_addr) {\n'
             '\t\t\trsc_trace->preflight_addr = msg->cmds[0].addr;\n'
             '\t\t\tcepheus_rsc_sample(RSC_SEND);\n'
             '\t\t}\n'
             '\t\treturn -ECANCELED;\n\t}\n'
             '\ttcs = get_tcs_for_msg(drv, msg);')
    if lease:
        edit(rsc, '#include "cepheus-rsc-trace-impl.h"',
             '#define CEPHEUS_RSC_LEASE 1\n#include "cepheus-rsc-trace-impl.h"')
        edit(rsc, '\tif (trace)\n\t\trsc_trace->send_calls++;',
             '\tif (trace && rsc_trace->lease) {\n'
             '\t\trsc_trace->lease_blocked++;\n\t\treturn -EBUSY;\n\t}\n'
             '\tif (trace)\n\t\trsc_trace->send_calls++;')


def rx2(src, here):
    for name in ('rsc-trace.h', 'rsc-trace-rx2.h'):
        shutil.copyfile(here / name, src / name)
    edit(src / 'loader.c', '#include "src/commands.c"',
         '#include "rsc-trace-rx2.h"\n#include "src/commands.c"')
    edit(src / 'src/commands.c', '\t\t} else if (starts_with(cmd, "oem darwin-read ") && !busy) {',
         '\t\t} else if (str_eq(cmd, "oem rsc-trace")) {\n\t\t\trsc_trace_export();\n'
         '\t\t} else if (starts_with(cmd, "oem darwin-read ") && !busy) {')


def rx2_arc(src, here):
    rx2(src, here)
    shutil.copyfile(here / 'arc-read-rx2.h', src / 'arc-read-rx2.h')
    edit(src / 'loader.c', '#include "src/commands.c"',
         '#include "arc-read-rx2.h"\n#include "src/commands.c"')
    edit(src / 'src/commands.c', '\t\tif (busy && (starts_with(cmd, "oem ramdisk")',
         '\t\tif (arc_broken && starts_with(cmd, "oem run")) {\n'
         '\t\t\tfb_reply("FAIL", "ambiguous ARC transport; reset before XNU");\n'
         '\t\t} else if (busy && (starts_with(cmd, "oem ramdisk")')
    edit(src / 'src/commands.c', '\t\t} else if (str_eq(cmd, "oem rsc-trace")) {',
         '\t\t} else if (str_eq(cmd, "oem arc-reset-test")) {\n\t\t\tarc_reset_test();\n'
         '\t\t} else if (str_eq(cmd, "oem arc-read")) {\n\t\t\tarc_export();\n'
         '\t\t} else if (str_eq(cmd, "oem rsc-trace")) {')
    edit(src / 'src/commands.c', '\t\tuint64_t now = READ_SYSREG(CNTVCT_EL0);\n\t\tif (now - last_pet > freq) {',
         '\t\tuint64_t now = READ_SYSREG(CNTVCT_EL0);\n\t\tarc_poll_reset(now);\n\t\tif (now - last_pet > freq) {')


def rx2_hold(src, here):
    rx2_arc(src, here)
    shutil.copyfile(here / 'arc-hold-rx2.h', src / 'arc-hold-rx2.h')
    edit(src / 'loader.c', '#include "rsc-trace-rx2.h"',
         '#define CEPHEUS_RSC_LEASE 1\n#include "rsc-trace-rx2.h"')
    edit(src / 'loader.c', '#include "src/commands.c"',
         '#include "arc-hold-rx2.h"\n#include "src/commands.c"')
    edit(src / 'src/commands.c', '\t\tif (arc_broken && starts_with(cmd, "oem run")) {',
         '\t\tif (!arc_lease_permits(cmd)) {\n'
         '\t\t\tfb_reply("FAIL", "GPU floor held by RX2");\n'
         '\t\t} else if (arc_broken && starts_with(cmd, "oem run")) {')
    edit(src / 'src/commands.c', '\t\t} else if (str_eq(cmd, "oem arc-reset-test")) {',
         '\t\t} else if (str_eq(cmd, "oem arc-hold")) {\n\t\t\tarc_lease_command(ARC_LEASE_ACQUIRE);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-held")) {\n\t\t\tarc_lease_command(ARC_LEASE_CHECK);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-release")) {\n\t\t\tarc_lease_command(ARC_LEASE_RELEASE);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-reset-test")) {')
    edit(src / 'src/commands.c', '\t\tarc_poll_reset(now);',
         '\t\tarc_lease_expire(now);\n\t\tarc_poll_reset(now);')


def rx2_native(src, here):
    rx2_hold(src, here)
    for name in ('gpu-lease.h', 'gpu-lease-rx2.h'):
        shutil.copyfile(here / name, src / name)
    edit(src / 'loader.c', '#include "src/othercore_start.c"',
         '#include <stdbool.h>\nstatic bool gpu_native_requested(const char *);\nstatic void gpu_lease_poll(void);\n'
         'static bool gpu_lease_publish(char *, unsigned *, unsigned, const char *, uint64_t);\n'
         '#include "src/othercore_start.c"')
    edit(src / 'loader.c', '#include "arc-hold-rx2.h"',
         '#include "arc-hold-rx2.h"\n#include "gpu-lease-rx2.h"')
    edit(src / 'src/run.c', '\tif (block_enabled) {\n\t\tstatic const char prefix[] = "ufs_shared_pa=0x";',
         '\tif (gpu_native_requested(pi.cmdline) &&\n'
         '\t    !gpu_lease_publish(ba->commandLine, &n, BOOT_LINE_LENGTH, pi.cmdline, kernel_budget)) {\n'
         '\t\tprint("GPU lease handoff unavailable\\n");\n\t\treturn 0;\n\t}\n'
         '\tif (block_enabled) {\n\t\tstatic const char prefix[] = "ufs_shared_pa=0x";')
    path = src / 'src/othercore_start.c'
    source = path.read_text()
    if source.count('block_poll();') != 2:
        raise ValueError('Expected two resident UFS polling sites')
    path.write_text(source.replace('block_poll();', 'block_poll(); gpu_lease_poll();'))
    edit(src / 'src/usb.c', 'if (running_live && block_enabled) { block_poll(); }',
         'if (running_live && block_enabled) { block_poll(); gpu_lease_poll(); }')
    edit(src / 'src/commands.c', '\t\tarc_lease_expire(now);',
         '\t\tgpu_lease_poll();\n\t\tarc_lease_expire(now);')


def rx2_vayu_clock(src, here):
    rx2_hold(src, here)
    shutil.copyfile(here / 'vayu-clock-rx2.h', src / 'vayu-clock-rx2.h')
    header = here.parents[2] / 'drivers/board/adreno640_vayu_clock.h'
    shutil.copyfile(header, src / header.name)
    edit(src / 'loader.c', '#include "src/commands.c"',
         '#include "vayu-clock-rx2.h"\n#include "src/commands.c"')
    edit(src / 'arc-hold-rx2.h', 'str_eq(cmd, "oem arc-release") || str_eq(cmd, "oem log")',
         'str_eq(cmd, "oem arc-release") || str_eq(cmd, "oem arc-vayu-clock") || str_eq(cmd, "oem log")')
    edit(src / 'src/commands.c', '\t\t} else if (str_eq(cmd, "oem arc-hold")) {',
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-clock")) {\n\t\t\tv640_rx_trial();\n'
         '\t\t} else if (str_eq(cmd, "oem arc-hold")) {')


def rx2_vayu_smmu(src, here):
    rx2_vayu_clock(src, here)
    shutil.copyfile(here / 'vayu-smmu-rx2.h', src / 'vayu-smmu-rx2.h')
    shutil.copyfile(here / 'vayu-smmu-worker-rx2.h', src / 'vayu-smmu-worker-rx2.h')
    shutil.copyfile(here / 'vayu-smmu-domain-rx2.h', src / 'vayu-smmu-domain-rx2.h')
    shutil.copyfile(here.parents[2] / 'drivers/board/smmu.h', src / 'smmu.h')
    edit(src / 'loader.c', '#include "src/commands.c"',
         '#include "vayu-smmu-rx2.h"\n#include "src/commands.c"')
    edit(src / 'arc-hold-rx2.h', 'str_eq(cmd, "oem arc-vayu-clock") || str_eq(cmd, "oem log")',
         'str_eq(cmd, "oem arc-vayu-clock") || str_eq(cmd, "oem arc-vayu-smmu") ||\n'
         '        str_eq(cmd, "oem arc-vayu-smmu-clocks") || str_eq(cmd, "oem arc-vayu-smmu-smr") ||\n'
         '        str_eq(cmd, "oem arc-vayu-smmu-domain") || str_eq(cmd, "oem log")')
    edit(src / 'src/commands.c', '\t\t} else if (str_eq(cmd, "oem arc-hold")) {',
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-smmu-clocks")) {\n\t\t\tv640_rx_smmu(V640_SMMU_CLOCKS);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-smmu")) {\n\t\t\tv640_rx_smmu(V640_SMMU_INVENTORY);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-smmu-smr")) {\n\t\t\tv640_rx_smmu(V640_SMMU_SMR_MASKS);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-smmu-domain")) {\n\t\t\tv640_rx_smmu(V640_SMMU_DOMAIN);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-hold")) {')


def rx2_vayu_gmu(src, here):
    rx2_vayu_smmu(src, here)
    repo = here.parents[2]
    firmware = (repo / 'build/cepheus-a640-stock/firmware/a640_gmu.bin').read_bytes()
    if hashlib.sha256(firmware).hexdigest() != '3ff0c02708bbe78641db887fa62f3a7f9337934d0c2ce0b961ef7c43172591d2':
        raise ValueError('Expected stock cepheus V12.5.1.0.RFAMIXM GMU firmware')
    segments = ((0, 0x30), (0x200, 0x140), (0x400, 0x38bc), (0x4000, 0x3a58),
                (0x40000, 0x1b20), (0x43fe0, 0x14), (0x57000, 0x308))
    offset = 0
    text = ['/* Stock cepheus a640_gmu.bin, generated in the isolated build. */']
    for i, (address, size) in enumerate(segments):
        if struct.unpack_from('<2I', firmware, offset) != (address, size):
            raise ValueError(f'Unexpected GMU segment {i}')
        offset += 16
        words = struct.unpack_from(f'<{size // 4}I', firmware, offset)
        offset += size
        text.append(f'static const uint32_t v640_gmu_fw_{i}[] = {{')
        for j in range(0, len(words), 8):
            text.append('    ' + ', '.join(f'0x{word:08x}u' for word in words[j:j+8]) + ',')
        text.append('};')
    if offset != len(firmware):
        raise ValueError('Unexpected GMU firmware size')
    (src / 'vayu-gmu-image.h').write_text('\n'.join(text) + '\n')
    text = ['/* Stock cepheus signed ZAP, generated in the isolated build. */']
    for symbol, filename, size, digest in (
            ('v640_zap_mdt', 'a640_zap.mdt', 6860,
             '7647178165d4fb23eb31e6c13fb937768a893bf494872b41d98cb2e6f226498f'),
            ('v640_zap_body', 'a640_zap.b02', 1968,
             'e24a4f483b71ea19715910f01e1abf94280756df731cad05df48fd7714e34198')):
        payload = (repo / 'build/cepheus-a640-stock/firmware' / filename).read_bytes()
        if len(payload) != size or hashlib.sha256(payload).hexdigest() != digest:
            raise ValueError(f'Expected stock cepheus firmware {filename}')
        words = struct.unpack(f'<{size // 4}I', payload)
        text.append(f'static const uint32_t {symbol}[] = {{')
        for j in range(0, len(words), 8):
            text.append('    ' + ', '.join(f'0x{word:08x}u' for word in words[j:j+8]) + ',')
        text.append('};')
    (src / 'vayu-gpu-zap-image.h').write_text('\n'.join(text) + '\n')
    sqe = (repo / 'build/cepheus-a640-stock/firmware/a630_sqe.fw').read_bytes()
    if len(sqe) != 32304 or hashlib.sha256(sqe).hexdigest() != (
            'a0e1b583f620fabe32729ce367959d1960638663244d7d0cfc21b9a5215a018b'):
        raise ValueError('Expected stock cepheus SQE firmware')
    words = struct.unpack('<8076I', sqe)
    text = ['/* Stock cepheus SQE, generated in the isolated build. */', 'static const uint32_t v640_cp_sqe[] = {']
    for j in range(0, len(words), 8):
        text.append('    ' + ', '.join(f'0x{word:08x}u' for word in words[j:j+8]) + ',')
    text.append('};')
    (src / 'vayu-gpu-sqe-image.h').write_text('\n'.join(text) + '\n')
    for name in ('vayu-gmu-memory-rx2.h', 'vayu-gmu-stage-rx2.h', 'vayu-gmu-tcm-rx2.h',
                 'vayu-gmu-cold-rx2.h', 'vayu-gpu-gx-rx2.h', 'vayu-gpu-zap-rx2.h', 'vayu-gpu-cp-rx2.h'):
        shutil.copyfile(here / name, src / name)
    for name in ('adreno640_vayu_hfi.h', 'adreno640_hfi_plan.h', 'cmd_db.h'):
        shutil.copyfile(repo / 'drivers/board' / name, src / name)

    edit(src / 'loader.c', '#include "vayu-smmu-rx2.h"',
         '#define V640_GMU_STAGING 1\n#include "vayu-smmu-rx2.h"')
    edit(src / 'arc-hold-rx2.h', 'str_eq(cmd, "oem arc-vayu-smmu-domain") || str_eq(cmd, "oem log")',
         'str_eq(cmd, "oem arc-vayu-smmu-domain") || str_eq(cmd, "oem arc-vayu-gmu-memory") ||\n'
         '        str_eq(cmd, "oem arc-vayu-gmu-tcm") || str_eq(cmd, "oem arc-vayu-gmu-boot") ||\n'
         '        str_eq(cmd, "oem arc-vayu-gmu-bw") || str_eq(cmd, "oem arc-vayu-gpu-gx") || str_eq(cmd, "oem log")')
    edit(src / 'src/commands.c', '\t\t} else if (str_eq(cmd, "oem arc-hold")) {',
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-gmu-memory")) {\n\t\t\tv640_rx_smmu(V640_SMMU_GMU_MEMORY);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-gmu-tcm")) {\n\t\t\tv640_rx_smmu(V640_SMMU_GMU_TCM);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-gmu-boot")) {\n\t\t\tv640_rx_smmu(V640_SMMU_GMU_BOOT);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-gmu-bw")) {\n\t\t\tv640_rx_smmu(V640_SMMU_GMU_BW);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-vayu-gpu-gx")) {\n\t\t\tv640_rx_smmu(V640_SMMU_GPU_GX);\n'
         '\t\t} else if (str_eq(cmd, "oem arc-hold")) {')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('component', choices=('uboot', 'rx2', 'rx2-arc', 'rx2-hold', 'rx2-vayu-clock',
                                              'rx2-vayu-smmu', 'rx2-vayu-gmu', 'rx2-native'))
    parser.add_argument('source', type=Path)
    parser.add_argument('--preflight', action='store_true', help='intercept one VRM read before TCS MMIO writes')
    parser.add_argument('--lease', action='store_true', help='allow RX2 to freeze the U-Boot DRV2 writer')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    if args.component == 'uboot':
        uboot(args.source, here, args.preflight, args.lease)
    else:
        if args.preflight or args.lease:
            parser.error('--preflight and --lease are U-Boot options')
        {'rx2': rx2, 'rx2-arc': rx2_arc, 'rx2-hold': rx2_hold,
         'rx2-vayu-clock': rx2_vayu_clock, 'rx2-vayu-smmu': rx2_vayu_smmu, 'rx2-vayu-gmu': rx2_vayu_gmu, 'rx2-native': rx2_native}[args.component](args.source, here)
