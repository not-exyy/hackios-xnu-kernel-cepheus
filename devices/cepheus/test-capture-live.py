#!/usr/bin/env python3
"""Exercise export failure isolation without a phone or a USB write."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

CAPTURE = Path(__file__).with_name('capture-live.py')
FAKE = r'''#!/usr/bin/env python3
import os, pathlib, sys
args=sys.argv[3:]
key=' '.join(args[:2])
with pathlib.Path(os.environ['TRACE']).open('a') as f: f.write(key+'\n')
mode=os.environ['MODE']
if (mode=='transport' and key=='getvar product') or (mode=='screen' and key=='oem screenshot') or (mode=='log' and key=='oem log'):
    print('FAILED test fault', file=sys.stderr); sys.exit(1)
state=pathlib.Path(os.environ['STATE'])
if key=='getvar product': print('product: xnuloader')
elif key=='getvar screen': print('screen: 1 1 4')
elif key=='getvar result': print('result: running 999 0')
elif key=='oem screenshot': state.write_text('screen')
elif key=='oem log': state.write_text('log')
elif args[0]=='get_staged':
    pathlib.Path(args[1]).write_bytes(bytes([33,22,11,255]) if state.read_text()=='screen' else b'kernel\0test\n')
else: sys.exit(2)
'''


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        fake = self.root / 'fastboot'
        fake.write_text(FAKE)
        fake.chmod(0o755)
        self.output = self.root / 'evidence'
        self.env = dict(os.environ, PATH=str(self.root)+os.pathsep+os.environ['PATH'],
                        TRACE=str(self.root/'trace'), STATE=str(self.root/'state'))

    def run_capture(self, mode):
        return subprocess.run([sys.executable, str(CAPTURE), str(self.output)],
                              env=dict(self.env, MODE=mode), capture_output=True, timeout=10)

    def report(self):
        return json.loads((self.output/'capture.json').read_text())

    def test_both_artifacts_and_screen_first(self):
        result = self.run_capture('ok')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.output/'screen.png').read_bytes().startswith(b'\x89PNG'))
        self.assertEqual((self.output/'kernel.log').read_text(), 'kerneltest\n')
        trace=(self.root/'trace').read_text()
        self.assertLess(trace.index('oem screenshot'), trace.index('oem log'))
        self.assertFalse(self.report()['errors'])

    def test_failed_screen_keeps_log(self):
        self.assertEqual(self.run_capture('screen').returncode, 1)
        self.assertIn('kernel.log', self.report()['artifacts'])
        self.assertNotIn('screen.png', self.report()['artifacts'])
        self.assertEqual(set(self.report()['errors']), {'screen'})

    def test_failed_log_keeps_screen(self):
        self.assertEqual(self.run_capture('log').returncode, 1)
        self.assertIn('screen.png', self.report()['artifacts'])
        self.assertEqual(set(self.report()['errors']), {'log'})

    def test_unresponsive_transport_does_not_export(self):
        self.assertEqual(self.run_capture('transport').returncode, 1)
        self.assertEqual((self.root/'trace').read_text(), 'getvar product\n')
        self.assertFalse(self.report()['artifacts'])
        self.assertEqual(set(self.report()['errors']), {'transport'})

    def test_preserves_existing_evidence(self):
        self.output.mkdir()
        marker=self.output/'screen.png'
        marker.write_bytes(b'original')
        self.assertEqual(self.run_capture('ok').returncode, 2)
        self.assertEqual(marker.read_bytes(), b'original')
        self.assertFalse((self.root/'trace').exists())


if __name__ == '__main__':
    unittest.main()
