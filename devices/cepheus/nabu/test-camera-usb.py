#!/usr/bin/env python3
"""Offline tests. Replace all fastboot, compiler and IOKit invocations."""
from contextlib import redirect_stdout
from hashlib import sha256
import io
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
BOOT = runpy.run_path(str(HERE.parent / 'boot-ufs.py'))['main']
BASE = HERE.parents[2] / 'build/cepheus-nabu'
STALL = 'FAILED (usb_write failed with status e00002ed)\nfastboot: error: Command failed\n'


class RX2:
    def __init__(self, kit, serial, fault=''):
        self.kit, self.fault = kit, fault
        self.serial = serial
        self.gpt = (kit / 'gpt-install.bin').read_bytes()
        self.resident = bytearray()
        self.recoveries = self.runs = self.reads = self.idle_checks = 0
        self.stalled = False

    def devices(self, command, **kwargs):
        assert command == ['fastboot', 'devices'] and not self.stalled
        if self.recoveries and self.fault == 'extra':
            return 'xnuloader fastboot\nother fastboot\n'
        if self.recoveries and self.fault == 'delay':
            self.fault = ''
            return ''
        return self.serial + ' fastboot\n'

    def call(self, cmd, **kwargs):
        def result(text='', code=0):
            return subprocess.CompletedProcess(cmd, code, text if kwargs.get('text') else text.encode(), b'')

        if cmd[0] == '/usr/bin/xcrun':
            return result()
        if Path(cmd[0]).name == 'rx2-camera-usb':
            old = f'{100 + self.recoveries:x}:01100000'
            if len(cmd) == 1:
                return result('77:02200000' if self.recoveries and self.fault == 'port' else old)
            assert cmd[1:] == ['--recover', old] and self.stalled and self.runs == 0
            if self.fault == 'identity':
                raise subprocess.CalledProcessError(3, cmd)
            self.stalled = False
            self.recoveries += 1
            return result()
        assert cmd[:3] == ['fastboot', '-s', self.serial] and not self.stalled
        args = cmd[3:]
        if args == ['getvar', 'product']:
            return result('product: cepheus\n')
        if args[0] == 'boot':
            self.serial = 'xnuloader'
            return result('Booting OKAY\n')
        if args == ['getvar', 'board']:
            return result('board: other\n' if self.recoveries and self.fault == 'board' else 'board: cepheus\n')
        if args == ['getvar', 'usb']:
            return result('usb: rx2 a=25 r=1 c=3 e=0 p=1 ms=146\n')
        if args == ['getvar', 'result']:
            self.idle_checks += 1
            busy = self.fault == 'running' or (self.fault == 'busy' and self.recoveries)
            return result('result: running\n' if busy else 'result: idle\n')
        if args == ['oem', 'gpt', '0']:
            self.reads += 1
            self.reply = b'wrong' if self.recoveries and self.fault == 'gpt' else self.gpt
        elif args == ['oem', 'ramdisk', 'crc']:
            assert self.idle_checks == self.reads == self.recoveries + 1
            self.reply = f'ramdisk crc: {len(self.resident)} bytes at 108000000\n'.encode()
            if self.resident:
                crc = zlib.crc32(self.resident) ^ int(bool(self.recoveries and self.fault == 'crc'))
                self.reply += f'ramdisk crc 0: {crc:x}\n'.encode()
        elif args[0] == 'get_staged':
            Path(args[1]).write_bytes(self.reply)
            return result(f"Uploading '{args[1]}' OKAY\n")
        elif args[0] == 'stage':
            path = Path(args[1])
            if self.fault == 'other':
                return result('FAILED (write timeout)', 1)
            if self.fault == 'limit' or (self.fault != 'run' and (
                    (path.name == 'piece' and self.resident and not self.recoveries)
                    or (path.name == 'run.xnup' and self.recoveries < 4))):
                self.stalled = True
                return result(STALL, 1)
            if path.name == 'piece':
                self.resident.extend(path.read_bytes())
            else:
                assert path.name == 'run.xnup' and self.resident == (self.kit / 'flashboot.apfs').read_bytes()
            return result(f"Sending '{path}' ({path.stat().st_size // 1024} KB) OKAY\n")
        elif args == ['oem', 'run']:
            self.runs += 1
            if self.fault == 'run':
                return result(STALL, 1)
        else:
            assert args in (['oem', 'log'], ['oem', 'ramdisk'], ['oem', 'ramdisk', 'none'],
                            ['oem', 'ramdisk', 'append']), args
        return result('OKAY\n')


class TestRecovery(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.kit = self.work / 'kit'
        self.kit.mkdir()
        self.words = ('ufs_write=0 ufs=2 ufs_native=0 root_apfs=ufs_darwin bootcpu=7 cam=5 cam_rear=1 '
                      'venus_probe=1 venus_stage=21 buttons=1 touchscreen=1')
        files = {'gpt-install.bin': b'gpt', 'flashboot.apfs': bytes((4 << 20) + 1024),
                 'ufs-install-proof.json': b'{"device_serial":"TEST-DEVICE","gpt_unchanged_after_write":true,"readback_matches":true}',
                 'cepheus-ufs-loader.img': b'rx2', 'bootargs.txt': self.words.encode(),
                 'platform.bin': b'p', 'identity.bin': b'i', 'root.apfs': b'r', 'kernel.macho': b'k'}
        hashes = {name: sha256(value).hexdigest() for name, value in files.items()}
        for name, value in files.items():
            (self.kit / name).write_bytes(value)
        self.manifest = dict(stage='native-ca', camera_probe='camera-live', camera_app_scenario='manual',
                             camera_sensor='main', venus_probe=True, venus_stage=21, bootargs=self.words,
                             physical_touch=True, physical_buttons=True, automatic_ui_input=False,
                             interactive_gpu=False, continuous_session=True,
                             files={k: dict(sha256=v) for k, v in hashes.items()},
                             openduet=dict(storage='read-only', ram_load_only=True, control=False,
                                           sha256=dict(boot_image=hashes['cepheus-ufs-loader.img'])))
        (self.kit / 'manifest.json').write_text(json.dumps(self.manifest))
        self.pins = dict(MI9_SERIAL='TEST-DEVICE', CAMERA_BOOTSTRAP=hashes['flashboot.apfs'], MI9_PROOF=hashes['ufs-install-proof.json'],
                         VENUS_RX2=hashes['cepheus-ufs-loader.img'])

    def exercise(self, fault='', kit=None):
        self.out = self.work / (fault or (kit or self.kit).name + '-evidence')
        self.out.mkdir()
        storage = BOOT.__globals__['ufs_var']
        if kit is None:
            self.rx = RX2(self.kit, self.pins['MI9_SERIAL'], fault)
            gpt = sha256(self.rx.gpt).hexdigest()
        else:
            serial = BOOT.__globals__['MI9_SERIAL']
            gpt = storage.GPT_SHA256
            self.assertTrue(serial and gpt and BOOT.__globals__['MI9_PROOF'],
                            'Local kits need FASTBOOT_SERIAL, CEPHEUS_UFS_PROFILE and CEPHEUS_PROOF_SHA256')
            self.rx = RX2(kit, serial, fault)
        (self.out / 'kit-manifest.json').write_bytes((self.rx.kit / 'manifest.json').read_bytes())
        argv = ['boot-ufs.py', str(self.rx.kit), '--seconds', '0', '--out', str(self.out)]
        with patch.object(sys, 'argv', argv), patch.object(sys, 'platform', 'darwin'), \
                patch.object(subprocess, 'Popen', side_effect=AssertionError('unexpected process')), \
                patch.object(subprocess, 'run', self.rx.call), patch.object(subprocess, 'check_output', self.rx.devices), \
                patch.dict(BOOT.__globals__, {} if kit else self.pins), \
                patch.object(storage, 'GPT_SHA256', gpt), \
                redirect_stdout(io.StringIO()):
            BOOT()

    def test_resume_piece_and_xnup(self):
        self.exercise('delay')
        self.assertEqual((self.rx.recoveries, self.rx.reads, self.rx.idle_checks, self.rx.runs), (4, 5, 5, 1))

    def test_refuse_unsafe_retry(self):
        for fault in ('running', 'busy', 'identity', 'port', 'extra', 'board', 'gpt', 'crc', 'other', 'limit', 'run'):
            with self.subTest(fault=fault):
                with self.assertRaises((RuntimeError, SystemExit, subprocess.CalledProcessError)):
                    self.exercise(fault)
                self.assertEqual(self.rx.runs, int(fault == 'run'))
                expected = 8 if fault == 'limit' else int(fault in ('busy', 'port', 'extra', 'board', 'gpt', 'crc'))
                self.assertEqual(self.rx.recoveries, expected)
                self.assertFalse((self.out / 'started.txt').exists())

    def test_wrong_device(self):
        self.pins['MI9_SERIAL'] = 'ANOTHER-DEVICE'
        with self.assertRaisesRegex(SystemExit, 'different device'):
            self.exercise()
        self.assertEqual(self.rx.runs, 0)
        self.assertEqual(self.rx.reads, 0)

    def test_scope(self):
        self.enterContext(patch.dict(BOOT.__globals__, self.pins))
        self.enterContext(patch.object(sys, 'platform', 'darwin'))
        gpt = self.manifest['files']['gpt-install.bin']['sha256']
        self.enterContext(patch.object(BOOT.__globals__['ufs_var'], 'GPT_SHA256', gpt))
        profile = BOOT.__globals__['camera_recovery_profile']
        args = type('Args', (), dict(write_var_store=False, seconds=0))
        proof = self.work / 'kit-manifest.json'
        proof.write_bytes((self.kit / 'manifest.json').read_bytes())
        self.assertTrue(profile(self.kit, self.work, args, 'TEST-DEVICE', self.words.split()))
        for delta in (dict(venus_stage=20), dict(storage_write={}), dict(physical_buttons=False),
                      dict(stage='camera-app'), dict(camera_app_scenario='video')):
            proof.write_text(json.dumps({**self.manifest, **delta}))
            (self.kit / 'manifest.json').write_bytes(proof.read_bytes())
            self.assertFalse(profile(self.kit, self.work, args, 'TEST-DEVICE', self.words.split()))
        proof.write_text(json.dumps(self.manifest))
        (self.kit / 'manifest.json').write_bytes(proof.read_bytes())
        for platform, serial, writable in [('linux', 'TEST-DEVICE', False), ('darwin', 'xnuloader', False),
                                            ('darwin', 'TEST-DEVICE', True), ('darwin', 'other', False)]:
            with patch.object(sys, 'platform', platform):
                args.write_var_store = writable
                self.assertFalse(profile(self.kit, self.work, args, serial, self.words.split()))

    def test_local_kits_and_manual_transport_evidence(self):
        kits = [BASE / f'a640-camera-venus-{kind}-ro-kit-20261228' for kind in ('live2', 'trio2')]
        if not all(k.is_dir() for k in kits):
            self.skipTest('Optional local Camera kits unavailable')
        for kit in kits:
            self.exercise(kit=kit)
            self.assertEqual((self.rx.recoveries, self.rx.runs), (4, 1))
            m = json.loads((kit / 'manifest.json').read_bytes())
            if m['camera_probe'] == 'camera-live':
                check = runpy.run_path(str(HERE.parent / 'a640/result.py'))['check_transport']
                check((self.out / 'transport.log').read_text(), m, (self.out / 'resident-crc.txt').read_bytes(),
                      zlib.crc32(self.rx.resident))


class ScreenRetry(unittest.TestCase):
    def test_complete_pairs_only(self):
        verify = runpy.run_path(str(HERE.parent / 'a640/run-metal.py'))['verify_live_metal']
        for camera, serial, state, expected in (
                (True, 'xnuloader', 'running', 13), (True, 'other', 'running', 4),
                (True, 'xnuloader', 'idle', 4), (False, 'xnuloader', 'running', 4)):
            with tempfile.TemporaryDirectory() as work:
                out = Path(work)
                (out / 'started.txt').write_text('0')
                def fail(python, script, capture, check):
                    self.assertEqual(script.name, 'capture-live.py')
                    capture.mkdir()
                    (capture / 'capture.json').write_text(json.dumps(dict(
                        serial=serial, finished_utc='now', errors={'screen': 'usb_read failed with status e00002ed'})))
                    (capture / 'result.txt').write_text(f'result: {state} 999 0\n')
                    return subprocess.CompletedProcess([], 1)
                with patch.dict(verify.__globals__, command=fail), self.assertRaises(RuntimeError):
                    verify(out, out, {}, continuous=True, writable=False, onboard_audio=True,
                           preview_mounts=set(), camera_live=camera)
                self.assertEqual(len(list(out.glob('metal-ready-*'))), expected)


if __name__ == '__main__':
    unittest.main()
