"""Host regression tests for recorded boot evidence."""
import runpy
import struct
import unittest
from pathlib import Path

from result import check_screen, diagnostic, xnup_payloads


class ResultTests(unittest.TestCase):
    def test_xnup_requires_all_entries_and_checked_boundaries(self):
        body = bytearray()
        for name in ('kernel', 'ramdisk', 'identity', 'platform', 'cmdline'):
            body.extend(struct.pack('<16sII', name.encode(), 1, 0) + b'x' + bytes(15))
        body.extend(bytes(24))
        package = bytearray(struct.pack('<4sI', b'XNUP', len(body))) + body
        self.assertEqual(bytes(xnup_payloads(package)['kernel']), b'x')
        for offset in (0, 4, 8, 24, 28, 33, len(package) - 1):
            changed = package.copy()
            changed[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                xnup_payloads(changed)

    def test_png_compares_pixels_and_skips_stride_padding(self):
        geometry = 'screen: 2 2 12\n'
        raw = bytes(range(24))
        png = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'capture-live.py'))['png_from_frame'](raw, geometry)
        self.assertEqual(check_screen(raw, png, geometry)['stride'], 12)
        for offset in (0, 13):
            changed = bytearray(raw)
            changed[offset] ^= 1
            with self.assertRaises(ValueError):
                check_screen(changed, png, geometry)
        changed[13] ^= 1
        changed[10] ^= 1  # row padding does not affect the exported RGB image
        check_screen(changed, png, geometry)

    def test_ddr_smem_requires_identity_complete_metadata_and_validated_spans(self):
        prefix = 'adreno: DDR SMEM '
        base = ['adreno: SMEM socinfo: format 0x10, SoC 0x153, revision 2.2',
                prefix + 'global 474 CLOCK_INFO present=1 bytes=32',
                prefix + 'global 473 CPR_CONFIG present=0 bytes=0',
                prefix + 'global 604 DDR_AOP present=1 bytes=900']
        hdr = prefix + '604 candidate version=1.0 MC bytes=520 offset=20 SHUB bytes=320 offset=540'
        crc = prefix + '604 verified spans CRC32 MC=01234567 SHUB=abcd0123'
        def check(rows):
            return diagnostic('ddr-smem', '\n'.join(rows))
        summary = check([*base, hdr, crc])
        self.assertEqual(summary['verdict'], 'ddr_smem_fingerprints_read')
        self.assertEqual(summary['table_crc32']['mc'], '01234567')
        self.assertEqual(summary['global_items']['473']['bytes'], None)
        self.assertEqual(check([*base, hdr])['verdict'], 'ddr_smem_directory_read')
        self.assertEqual(check([*base, hdr.replace('1.0', '2.0')])['table_crc32'], None)
        self.assertEqual(check([*base[:3], base[3].replace('1 bytes=900', '0 bytes=0')])['verdict'], 'ddr_smem_directory_read')
        for rows in (base, base[1:] + [hdr, crc], [*base, hdr.replace('1.0', '2.0'), crc],
                     [*base, hdr.replace('540', '536'), crc], [*base, hdr.replace('540', '888'), crc],
                     [*base, hdr, crc, crc], base[:2] + base[3:], [*base, crc]):
            self.assertEqual(check(rows)['verdict'], 'inconclusive')

    def test_ddr_smem_v11_requires_exact_live_shape(self):
        log = """adreno: SMEM socinfo: format 0x10, SoC 0x153, revision 2.2
adreno: DDR SMEM global 474 CLOCK_INFO present=0 bytes=0
adreno: DDR SMEM global 473 CPR_CONFIG present=0 bytes=0
adreno: DDR SMEM global 604 DDR_AOP present=1 bytes=1033
adreno: DDR SMEM 604 candidate version=1.1 MC bytes=520 offset=24 SHUB bytes=320 offset=544
adreno: DDR SMEM 604 verified spans CRC32 MC=6179fd35 SHUB=4c596879"""
        self.assertEqual(diagnostic('ddr-smem', log)['verdict'], 'inconclusive')
        report = diagnostic('ddr-smem-v11', log)
        self.assertEqual(report['table_crc32'], {'mc': '6179fd35', 'shub': '4c596879'})
        for before, after in [('1033', '1032'), ('offset=24', 'offset=20'), ('544', '548'), ('1.1', '2.1')]:
            self.assertEqual(diagnostic('ddr-smem-v11', log.replace(before, after))['verdict'], 'inconclusive')

    def test_rsc_history_counts_and_slots(self):
        log = """adreno: ARC cx.lvl at 0x30000: 8 levels, highest 416, required >= 48
adreno: ARC mx.lvl at 0x30010: 8 levels, highest 416, required >= 1
adreno: A640 ARC coverage for the reference OPPs: confirmed
adreno: RSC history DRV2 config=0x800c8104 ACTIVE=2 slots=16 idle=1 stable=1
adreno: RSC history TCS0 slot=15 cx.lvl enabled=0 MSGID=0x10108 DATA=0x3 comparable=1
adreno: RSC history TCS0 CMD_ENABLE=0 nonzero=4 matches=1 comparable=1
adreno: RSC history TCS1 slot=0 mx.lvl enabled=1 MSGID=0x10008 DATA=0xb comparable=0
adreno: RSC history TCS1 CMD_ENABLE=0x1 nonzero=2 matches=1 comparable=0
adreno: RSC history retained slots only; applied AP rail votes unknown"""
        good = diagnostic('rsc-history', log)
        self.assertEqual(good['verdict'], 'stable_idle_active_slots_read')
        self.assertFalse(good['active_tcs'][0]['slots'][0]['enabled'])
        self.assertIsNone(good['applied_ap_rail_votes'])
        for bad in (log.replace('stable=1', 'stable=0'), log.replace('enabled=1', 'enabled=0'),
                    log.replace('nonzero=4', 'nonzero=0'), log.replace('matches=1', 'matches=2'),
                    log.replace('DATA=0x3', 'DATA=0xb'), log.replace('slot=15', 'slot=16')):
            self.assertEqual(diagnostic('rsc-history', bad)['verdict'], 'inconclusive')

    def test_cx_and_gmu_clock_evidence(self):
        lines = [
            'A640 verified stock firmware in md1; SQE 0x16ee190 GMU 0x20000105 (7 blocks) ZAP PT_LOAD 1968 bytes',
            'A640 CX trial: sampling GPUCC CX GDSCR and HW_CTRL',
            'A640 CX trial: initial GDSCR=0x222001 HW_CTRL=0x5ff4',
            'A640 CX trial: requesting CX on',
            'A640 CX trial: on=1 GDSCR=0xf8222000 HW_CTRL=0x80001fe0',
            'A640 GMU root initial CMD=0x80000000 CFG=0 CX_GMU=0x80004220 GX_GMU=0x80000000 CXO=0x1',
            'A640 GMU root requesting isolated XO clock',
            'A640 GMU root on=1 restored=1 CMD_at_poll=0x2',
            'A640 CX trial: restoring SW_COLLAPSE',
            'A640 CX trial: on=1 restored=1 GDSCR=0x222001 HW_CTRL=0x5ff4',
        ]
        def verdict(rows):
            return diagnostic('gmu-clocks', '\n'.join('adreno: ' + line for line in rows))['verdict']
        self.assertEqual(verdict(lines), 'gmu_xo_root_enabled_and_restored')
        self.assertEqual(verdict(lines[1:]), 'cx_enabled_and_restored')
        self.assertEqual(verdict(lines[:-1]), 'inconclusive')
        self.assertEqual(verdict(lines[:5] + lines[8:]), 'cx_enabled_and_restored')

    def test_qmp_negotiation_and_close_are_independent(self):
        start = 'adreno: QMP negotiation: acknowledged, AP link ack 0xffff channel ack 0xffff, no payload sent'
        end = 'adreno: QMP close: AP link ack 0xffff, AP channel ack 0xffff0000, remote channel 0xffff ack 0xffff, link down 0'
        report = diagnostic('qmp-link', start + '\n' + end)
        self.assertEqual(report['qmp_open']['outcome'], 'acknowledged')
        self.assertEqual(report['verdict'], 'qmp_close_incomplete')
        self.assertFalse(report['qmp_close']['link_down'])
        self.assertEqual(diagnostic('qmp-link', start)['verdict'], 'inconclusive')


if __name__ == '__main__':
    unittest.main()
