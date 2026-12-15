#!/usr/bin/env python3
"""A summary line alone must never pass the texture hardware report."""
from pathlib import Path
import runpy
import unittest

verify = runpy.run_path(str(Path(__file__).with_name('result.py')))['texture_verification']


def completed_log(extended=True):
    names = ['sample16', 'blend16', 'blend8', 'mrt', 'fetch1', 'fetch2']
    if extended:
        names += ['dual', 'dualoff', 'coverage1', 'overlap']
    lines = []
    for fence, name in enumerate(names, 1):
        lines += [f'adreno-native: user fence={fence} observed={fence} RPTR=156 WPTR=156 fault=0 gpu_fsr=0x400 gmu_fsr=0x400 global=0',
                  f'CEPHEUS_TEXTURE test={name} status=4 fence={fence} passed=1 fresh=1 error=none']
        for target in range(2 if name in ('mrt', 'coverage1', 'overlap') else 1):
            lines += [f'CEPHEUS_TEXTURE test={name} target={target} pixels=4096 expected=0x1234 first=0x1234 wrong=0 guard_pixels=260 guard_value=0xa5 guards=0 bad_x=-1 bad_y=-1 bad_value=0']
    lines += [f'CEPHEUS_TEXTURE trials={len(names)} passed={len(names)} verified=1',
              'CEPHEUS_TEXTURE result=0 holding for diagnostic reset']
    return '\n'.join(lines)


class HardwareReport(unittest.TestCase):
    def test_both_probe_versions(self):
        self.assertTrue(verify(completed_log(False)))
        self.assertTrue(verify(completed_log(True)))

    def test_summary_is_not_evidence(self):
        self.assertFalse(verify('CEPHEUS_TEXTURE trials=10 passed=10 verified=1'))
        log = completed_log()
        self.assertFalse(verify('\n'.join(row for row in log.splitlines() if not row.startswith('adreno-native:'))))

    def test_failed_or_missing_readback(self):
        log = completed_log()
        for bad in [log.replace('guards=0', 'guards=1', 1),
                    log.replace('first=0x1234', 'first=0x1235', 1),
                    log.replace('wrong=0', 'wrong=1', 1),
                    '\n'.join(row for row in log.splitlines() if 'test=coverage1 target=1' not in row)]:
            self.assertFalse(verify(bad))

    def test_fault_or_reused_fence(self):
        log = completed_log()
        for bad in [log.replace('fault=0 ', 'fault=0x1 ', 1),
                    log.replace('gpu_fsr=0x400', 'gpu_fsr=0x402', 1),
                    log.replace('global=0', 'global=0x1', 1),
                    log.replace('test=blend16 status=4 fence=2', 'test=blend16 status=4 fence=1', 1),
                    log.replace('observed=1 ', 'observed=0 ', 1)]:
            self.assertFalse(verify(bad))


if __name__ == '__main__':
    unittest.main()
