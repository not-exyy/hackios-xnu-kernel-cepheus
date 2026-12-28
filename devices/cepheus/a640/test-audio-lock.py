#!/usr/bin/env python3
"""Synthetic, offline checks for the lock and HAL evidence classifier."""
from pathlib import Path
import runpy
import unittest

correlate = runpy.run_path(str(Path(__file__).with_name('verify-audio-lock.py')))['correlate']
GOOD = '''CEPHEUS_RESOURCES AudioHAL verified=1 readonly=1 files=5
AMFI launchd cache: verified the 24B156 signature and all cache pages
sound: WHAT DARWIN PLAYS GOES TO THE SPEAKERS
CEPHEUS_HAL initialized pid=76 device_open=1 error=0
CEPHEUS_AUDIO t=30 audiomxd=76 executable=1 hal=1 ram_hal=0 virtual=1 device=1
tl: p 4 1 0 0 at 117500000
tl: p 5 1 0 0 at 117600000
hakios: input: touch detection mode 0x1fe
CEPHEUS_HAL speaker_start pid=76 device_open=1
sound: Darwin plays: the amplifiers are started at 11:10:05.8 UTC (117.8 s after the kernel began)
cs35l41: STARTED (IRQ1_STATUS1 0x1400000): powered up, the amplifier on, muted
sound: the amplifiers are up 46 ms after the first write that was not silence
CEPHEUS_HAL speaker_stop pid=76 frames=28800 refused=0 peak=3276
sound: three seconds of silence: the amplifiers are stopped
sound: the guard until the amplifiers stopped: peaks in 3276, out 3276 (of 32768)
cs35l41: stopped, muted and powered down
tl: p 4 1 0 0 at 125600000
tl: p 5 1 0 0 at 125700000
'''


class AudioProof(unittest.TestCase):
    def test_long_playback_with_silent_tail(self):
        quiet = GOOD.replace('peaks in 3276, out 3276', 'peaks in 0, out 3')
        report = 'sound: the guard, 5 s: peaks in 5128, out 4921 (of 32768)\n'
        long_play = quiet.replace('CEPHEUS_HAL speaker_stop', report + 'CEPHEUS_HAL speaker_stop')
        for hal_only in [True, False]:
            state = correlate(long_play, hal_only)
            self.assertTrue(state['verified'])
            self.assertEqual((state['guard_peak_in'], state['guard_peak_out']), (5128, 4921))
            self.assertEqual(state['guard_window'], '5 s')
            for bad in (report + quiet, quiet + report, long_play.replace('out 4921', 'out 0'),
                        long_play.replace('until the amplifiers stopped', 'truncated')):
                self.assertFalse(correlate(bad, hal_only)['verified'])

    def test_isolated_playback(self):
        state = correlate(GOOD)
        self.assertTrue(state['verified'])
        self.assertEqual(state['hal']['nonzero_cycles'], 1)
        self.assertEqual(state['audibility'], 'not measured')

    def test_direct_or_failed(self):
        for line in ['sound_test: 96000 frames written straight to the device',
                     '$ /hakios/bin/sound_test wait 95 raw 2 &',
                     'cs35l41: a fault, amplifier held in reset',
                     'sound: THE AMPLIFIERS ARE GIVEN UP ON']:
            with self.subTest(line=line):
                self.assertFalse(correlate(GOOD + line)['verified'])

    def test_trigger_and_timing(self):
        for bad in [GOOD.replace('0x1fe', '0x1'), GOOD.replace('117.8 s', '123.0 s'),
                    GOOD.replace('125600000', '122600000'), GOOD.replace('out 3276', 'out 0'),
                    GOOD.replace('STARTED', 'PREPARED'), GOOD.replace('powered down', 'unconfirmed'),
                    GOOD.replace('verified=1', 'verified=0'), GOOD.replace('24B156', '24B119')]:
            self.assertFalse(correlate(bad)['verified'])

    def test_hal_independent_of_amp(self):
        for bad in [GOOD.replace('speaker_stop pid=76', 'speaker_stop pid=77'),
                    GOOD.replace('device_open=1', 'device_open=0'),
                    GOOD.replace('refused=0', 'refused=64'), GOOD.replace('peak=3276', 'peak=0'),
                    GOOD.replace('frames=28800', 'frames=0')]:
            self.assertEqual(correlate(bad)['hal']['nonzero_cycles'], 0)

    def test_discontinuous_log(self):
        state = correlate(GOOD.split('tl: p')[0] + 'tl: f fence 1 at 110000000\ntl: f fence 9 at 224000000')
        self.assertFalse(state['verified'])
        self.assertEqual(state['frame_log_gaps_us'], [[110000000, 224000000]])

    def test_hal_without_button_attribution(self):
        manual = GOOD.replace('125600000', '119600000').replace('125700000', '119700000')
        self.assertFalse(correlate(manual)['verified'])
        self.assertTrue(correlate(manual, hal_only=True)['verified'])
        for bad in [manual.replace('device=1', 'device=0'), manual.replace('virtual=1', 'virtual=0'),
                    manual.replace('audiomxd=76', 'audiomxd=86'), manual.replace('peak=3276', 'peak=0'),
                    manual.replace('refused=0', 'refused=10'), manual.replace('out 3276', 'out 0'),
                    manual.replace('STARTED', 'FAILED'), manual + 'sound_test: 96000 frames written straight to the device']:
            self.assertFalse(correlate(bad, hal_only=True)['verified'])


if __name__ == '__main__':
    unittest.main()
