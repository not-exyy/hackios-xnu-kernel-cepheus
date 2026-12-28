#!/usr/bin/env python3
"""Prepare the cepheus XNU engine from the measured RX2 sequences and signed stock files."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f'RX2 source changed at {old!r}')
    return text.replace(old, new)


def between(text, start, end):
    if text.count(start) != 1 or text.count(end) != 1:
        raise ValueError(f'RX2 source changed between {start!r} and {end!r}')
    return text[text.index(start):text.index(end, text.index(start))]


def words(symbol, blob):
    data = struct.unpack(f'<{len(blob) // 4}I', blob)
    rows = [', '.join(f'0x{v:08x}u' for v in data[i:i + 8]) for i in range(0, len(data), 8)]
    return f'static const uint32_t {symbol}[] = {{\n    ' + ',\n    '.join(rows) + '\n};\n'


def stock(firmware):
    manifest = json.loads((HERE.parent / 'a640-stock.json').read_text())
    entries = {Path(e['path']).name: e for e in manifest['firmware'] if 'path' in e}

    def load(name):
        blob = (firmware / name).read_bytes()
        info = entries[name]
        if len(blob) != info['bytes'] or hashlib.sha256(blob).hexdigest() != info['sha256']:
            raise ValueError(f'Unexpected stock firmware {name}')
        return blob

    blob = load('a640_gmu.bin')
    pos = 0
    output = []
    for i, (addr, size) in enumerate(((0, 0x30), (0x200, 0x140), (0x400, 0x38bc),
                                      (0x4000, 0x3a58), (0x40000, 0x1b20),
                                      (0x43fe0, 0x14), (0x57000, 0x308))):
        if struct.unpack_from('<II', blob, pos) != (addr, size):
            raise ValueError(f'Unexpected stock GMU block {i}')
        pos += 16
        output.append(words(f'v640_gmu_fw_{i}', blob[pos:pos + size]))
        pos += size
    if pos != len(blob):
        raise ValueError('Unexpected trailing GMU data')
    for symbol, name in [('v640_cp_sqe', 'a630_sqe.fw'), ('v640_zap_mdt', 'a640_zap.mdt'),
                         ('v640_zap_body', 'a640_zap.b02')]:
        output.append(words(symbol, load(name)))
    return '\n'.join(output)


def prepare(dest, firmware):
    dest.mkdir(parents=True, exist_ok=True)
    subprocess.run([sys.executable, HERE / 'prepare-native-render.py',
                    dest / 'native-render-stream.inc'], check=True)
    subprocess.run([sys.executable, HERE / 'prepare-native-compute.py', dest], check=True)
    source = lambda stem: (HERE / f'vayu-{stem}-rx2.h').read_text()
    inventory = source('smmu')
    inventory = between(inventory, 'enum {', 'enum v640_smr_state')
    inventory = replace_once(inventory, '#include "vayu-smmu-worker-rx2.h"', '')
    inventory = inventory.replace('secondary CPU', 'native XNU')
    cp = source('gpu-cp')
    cp = replace_once(cp, '#include "vayu-gpu-sqe-image.h"', '')
    cp = replace_once(cp, between(cp, '\tconst uint64_t limit =', '\tmemset(m, 0, sizeof(*m));'),
                      '\tconst uint64_t page = v640_cp_dma.pa;\n'
                      '\tstruct v640_cp_memory *m = (void *)v640_cp_dma.va;\n'
                      '\tif (r->domain.bank != 1 || r->page_bytes != 4096) return;\n')
    for member in ('ring', 'sqe', 'scratch'):
        cp = replace_once(cp, f'(uintptr_t)m->{member} ', f'(page + __builtin_offsetof(struct v640_cp_memory, {member})) ')
    cp = replace_once(cp, 'flush_dcache(page, page + sizeof(*m));',
                      'hakios_cache_flush((uintptr_t)m, (uintptr_t)m + sizeof(*m));')
    trial = 'static void\nv640_cp_trial('
    cp = replace_once(cp, trial, (HERE / 'native-blit.h').read_text() + '\n' +
                      (HERE / 'native-render.h').read_text() + '\n' +
                      (HERE / 'native-compute.h').read_text() + '\n' + trial)
    sqe = '\tmemcpy(m->sqe, v640_cp_sqe + 1, sizeof(v640_cp_sqe) - 4);'
    cp = replace_once(cp, sqe, '''\tstruct v640_blit_pages *blit = (void *)v640_blit_dma.va;
	if (v640_native_mode >= 3 && !v640_native_blit_prepare(m, blit))
		return;
	if (v640_native_mode == 5 && !v640_native_render_prepare(m, (void *)v640_render_dma.va))
		return;
	if (v640_native_mode == 4 && !v640_native_compute_prepare(m, (void *)v640_compute_dma.va))
		return;
''' + sqe)
    cp_pass = '\t\tr->gpu_cp.phase = 6;\n}'
    cp = replace_once(cp, cp_pass, r'''		r->gpu_cp.phase = 6;
	if (r->gpu_cp.phase == 6 && v640_native_mode >= 3) {
		printf("adreno: A640 native CP smoke RPTR=%u WPTR=%u fence=%#x expected=%#x marker=%#x\n",
		    r->gpu_cp.rptr, r->gpu_cp.wptr, r->gpu_cp.fence, r->gpu_cp.expected_fence, r->gpu_cp.marker);
		struct v640_blit_result result = {0};
		v640_blit_verified = v640_native_blit(r, m, blit, cb, gmucb, &result);
		printf("adreno: A640 native blit verified=%u compared=%u wrong=%u first_bad_pixel=%#x first_bad_value=%#x color_fence=%#x cache_fence=%#x marker=%#x RPTR=%u WPTR=%u\n",
		    (unsigned)v640_blit_verified, result.compared, result.wrong, result.first_bad_pixel,
		    result.first_bad_value, result.color_fence, result.cache_fence, result.marker,
		    r->gpu_cp.rptr, r->gpu_cp.wptr);
	}
	if (r->gpu_cp.phase == 6 && v640_blit_verified && v640_native_mode == 5) {
		struct v640_render_result result = {0};
		v640_render_verified = v640_native_render(r, m, (void *)v640_render_dma.va, cb, gmucb, &result);
		printf("adreno: A640 native render verified=%u compared=%u wrong=%u guards=%u first=%u value=%#x color=%u cache=%u fence=%#x expected=%#x submitted=%u completed=%u RPTR=%u WPTR=%u\n",
		    (unsigned)v640_render_verified, result.compared, result.wrong, result.guard_errors,
		    result.first_bad_pixel, result.first_bad_value, result.color_fence, result.cache_fence,
		    result.fence, result.expected_fence, result.submitted, result.completed,
		    r->gpu_cp.rptr, r->gpu_cp.wptr);
	}
	if (r->gpu_cp.phase == 6 && v640_blit_verified && v640_native_mode == 4) {
		struct v640_compute_result result = {0};
		v640_compute_verified = v640_native_compute(r, m, (void *)v640_compute_dma.va, cb, gmucb, &result);
		printf("adreno: A640 native compute verified=%u compared=%u wrong=%u guards=%u first=%u value=%#x rb=%u cache=%u fence=%#x expected=%#x submitted=%u completed=%u RPTR=%u WPTR=%u\n",
		    (unsigned)v640_compute_verified, result.compared, result.wrong, result.bad_guard,
		    result.first_bad, result.observed, result.rb_done, result.cache_done,
		    result.fence, result.expected_fence, result.submitted, result.completed,
		    r->gpu_cp.rptr, r->gpu_cp.wptr);
	}
}''')
    gx = replace_once(source('gpu-gx'), '#include "vayu-gpu-zap-rx2.h"', '')
    gx = replace_once(gx, '#include "vayu-gpu-cp-rx2.h"', cp)
    gx = replace_once(gx, 'release:\n',
                      '\tif (v640_native_mode >= 6 && r->gpu_cp.phase == 6 && v640_blit_verified) return;\nrelease:\n')
    # Only the native XNU diagnostic can select another stock performance row.
    # RX2 uses the original source with its original checks and clocks.
    gx = replace_once(gx, 'static const uint32_t vote[] = { 0x0050041e, 1, 1, 0xff };',
                      'const uint32_t vote[] = { 0x0050041e, 1, v640_native_gx345 ? 2u : 1u, 0xff };')
    gx = replace_once(gx, 'fb_reply("INFO", "requesting the 257 MHz GX performance level");',
                      'if (v640_native_gx345) {\n'
                      '\t\tif (hakios_loader_stop_requested()) return;\n'
                      '\t\tfb_reply("INFO", "requesting the 345 MHz GX performance level");\n'
                      '\t} else {\n\t\tfb_reply("INFO", "requesting the 257 MHz GX performance level");\n\t}')
    gx = replace_once(gx, 'r->gpu_gx.phase = 3;',
                      'if (v640_native_gx345 && (r->gpu_gx.ack[2] != 0x0041031e ||\n'
                      '\t    r->gpu_gx.echo[2] != vote[0] || r->gpu_gx.verdict[2] || hakios_loader_stop_requested())) return;\n'
                      '\tr->gpu_gx.phase = 3;')
    gx = replace_once(gx, 'if (r->gpu_gx.hz < 247000000 || r->gpu_gx.hz > 267000000 ||',
                      'const uint32_t expected_hz = v640_native_gx345 ? 345000000 : 257000000;\n'
                      '\tif (r->gpu_gx.hz < expected_hz - 10000000 || r->gpu_gx.hz > expected_hz + 10000000 ||')
    cold = source('gmu-cold')
    cold = replace_once(cold, 'table->queue[0].write = end_write;',
                        'if (v640_native_gx345 && words[0] == 0x0050041e && hakios_loader_stop_requested())\n'
                        '\t\treturn false;\n\ttable->queue[0].write = end_write;')
    cold = replace_once(cold, '!adreno640_build_perf(rails, perf)',
                        '!adreno640_build_perf(rails, perf) || !v640_native_opp(perf)')
    cold = replace_once(cold, 'if (!perf_accepted)',
                        'if (!perf_accepted || (v640_native_gx345 && reply.ack != 0x00010304))')
    cold = replace_once(cold, '#define HAKIOS_CMD_DB_FREESTANDING', '')
    cold = replace_once(cold, '(const void *)(uintptr_t)pa', '(const void *)(v640_cmd_db_va + pa - 0x85f20000u)')
    cold = replace_once(cold, '#include "vayu-gpu-gx-rx2.h"', gx)
    # The native argument is the kernel view of the GMU pages. The SMMU TTBR keeps their PA.
    tcm = replace_once(source('gmu-tcm'), '#include "vayu-gmu-cold-rx2.h"', cold)
    domain = source('smmu-domain')
    domain = replace_once(domain, '#include "vayu-gmu-tcm-rx2.h"', tcm)
    domain = replace_once(domain, between(domain, '#ifdef V640_GMU_STAGING\n\tconst unsigned pages',
                                          '\tconst uint64_t ttbr = page | (uint64_t)asid'),
                          '\tconst uint64_t page = v640_gmu_dma.pa;\n'
                          '\tif (!mapped || !v640_prepare_gmu_pages()) return false;\n')
    domain = replace_once(domain, between(domain, '\t\tif (v640_gmu_inspect_memory', '\n\t}\n#endif\n\nrollback:'),
                          '\t\t(void)v640_gmu_tcm_trial(r, mode, v640_gmu_dma.va, cb);\n'
                          '\t\treturn false; /* Preserve the domain and DMA pages until cold reset. */')
    domain = replace_once(domain, 'return !EFI_ERROR(BS->free_pages(page, pages));', 'return true;')
    for old, new in [('READ_SYSREG(CNTVCT_EL0)', 'now_us()'), ('READ_SYSREG(CNTFRQ_EL0)', '1000000ULL'),
                     ('clean_dcache(', 'hakios_cache_clean('), ('flush_dcache(', 'hakios_cache_flush('),
                     ('arc_mmio(', 'v640_rx_read(')]:
        domain = domain.replace(old, new)
    for forbidden in ('BS->', 'READ_SYSREG', 'psci_call(', 'EFI_ERROR', '(uintptr_t)m->ring + 4096'):
        if forbidden in domain:
            raise ValueError(f'RX2 environment dependency survived: {forbidden}')
    domain = domain.replace('secondary CPU', 'native XNU').replace('on the second CPU', 'through native MMIO')
    banner = '/* Generated from cepheus/a640 for use inside the XNU board driver. */\n'
    for name, data in [('native-inventory.h', inventory), ('native-sequence.h', domain),
                       ('native-stock.h', stock(firmware)), ('native-memory.h', source('gmu-memory'))]:
        (dest / name).write_text(banner + data)
    # XNU locates this directory through its generated board include path.
    for name in ('smmu.h', 'adreno640_vayu_clock.h', 'adreno640_vayu_hfi.h',
                 'adreno640_hfi_plan.h', 'cmd_db.h'):
        shutil.copyfile(REPO / 'drivers/board' / name, dest / name)
    shutil.copyfile(HERE / 'native-engine.h', dest / 'native-engine.h')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', nargs='?', type=Path, default=REPO / 'build/boards/a640-native')
    parser.add_argument('--firmware', type=Path, default=REPO / 'build/cepheus-a640-stock/firmware')
    args = parser.parse_args()
    prepare(args.destination, args.firmware)
