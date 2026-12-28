#!/usr/bin/env python3
"""Offline startup tests. No fastboot, no changes to the attached device."""
from contextlib import contextmanager
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch

here=Path(__file__).resolve().parent
cam=runpy.run_path(str(here/'gallery-camera.py'))
session=runpy.run_path(str(here/'gallery-session.py'))


@contextmanager
def camera_kit():
    """Use the verified kit if installed. Otherwise exercise the same checks on fixtures."""
    if cam['KIT'].exists():
        cam['verify_kit']()
        yield session['TOOLS'], cam['SAVER']
        return
    fixture = runpy.run_path(str(here.parent / 'test-ufs-var.py'))['synthetic_profile']
    with fixture() as profile:
        storage = runpy.run_path(str(here.parent / 'ufs_var.py'))
        kit, auto, tools = (profile.parent / name for name in ('kit', 'auto', 'tools'))
        for folder in (kit, auto, tools):
            folder.mkdir()
        args = 'ufs_write=0 ufs_native=0 var_store=1'
        (auto/'bootargs.txt').write_text(args)
        (kit/'bootargs.txt').write_text(args + ' software_watchdog=0 cpufreq=0 ddr=0 sensors=0 '
             'ftm5_ramlog=1 ftm5_probe=2 ftm5_panel=1 ftm5_pmic=1 ftm5_pins=1 ftm5_scl=2 ftm5_boost=1 touchscreen=1')
        for name in ('kernel.macho', 'camera-store'):
            (tools/name).write_bytes(name.encode())
        for name in ('root.apfs', 'kernel.macho', 'platform.bin', 'identity.bin',
                     'flashboot.apfs', 'ufs-install-proof.json', cam['IMAGE']):
            (kit/name).write_bytes(name.encode())
        (kit/'gpt-install.bin').write_bytes(storage['GPT_PATH'].read_bytes())
        digest = cam['digest']
        files = {f.name: {'sha256': digest(f)} for f in kit.iterdir()}
        (kit/'manifest.json').write_text(json.dumps({'files': files}))
        pins = dict(KIT=kit, AUTO=auto, TOOLS=tools, SERIAL='TEST-DEVICE', archive={'V': storage},
                    MANIFEST=digest(kit/'manifest.json'), AUTOMATIC=digest(auto/'bootargs.txt'),
                    ARCHIVE_KERNEL=digest(tools/'kernel.macho'),
                    boot=dict(VENUS_RX2=digest(kit/cam['IMAGE']), CAMERA_BOOTSTRAP=digest(kit/'flashboot.apfs'),
                              MI9_PROOF=digest(kit/'ufs-install-proof.json')))
        with patch.dict(cam['verify_kit'].__globals__, pins):
            cam['verify_kit']()
            yield tools, sha256(b'camera-store').hexdigest()


class Profile(unittest.TestCase):
    def test_kits(self):
        with camera_kit() as (tools, saver):
            self.assertEqual(cam['digest'](tools/'camera-store'), saver)
            for bad in (None, '0'*64):
                with patch.dict(cam['verify_kit'].__globals__, archive={'V': {'GPT_SHA256': bad}}):
                    with self.assertRaisesRegex(ValueError, 'CEPHEUS_UFS_PROFILE'):
                        cam['verify_kit']()

    def test_initial_loader(self):
        check = cam['check_initial_loader']
        pin = sha256(b'host-only image').hexdigest()
        key = 'CEPHEUS_GALLERY_INITIAL_LOADER_SHA256'
        rows = [dict(state='empty'), dict(state='verified', generation=262)]
        with patch.dict(os.environ):
            os.environ.pop(key, None)
            for mode in ('record', 'manual'):
                with self.assertRaisesRegex(ValueError, key):
                    check(mode, 0, rows, pin)
            for bad in ('', 'bad', '0'*64):
                os.environ[key] = bad
                with self.assertRaises(ValueError):
                    check('record', 0, rows, pin)
            os.environ[key] = pin
            check('record', 0, rows, pin)
            check('manual', 0, rows, pin)
            for slot, state in ((1, rows), (0, [rows[0], dict(generation=263)]),
                                (0, [dict(state='verified'), rows[1]])):
                with self.assertRaisesRegex(ValueError, 'original empty library'):
                    check('record', slot, state, pin)

    def test_gestures(self):
        self.assertFalse(cam['job']('manual'))
        for mode in ('photos','review','library','viewer'):
            self.assertNotIn('tap 0.50 0.828',cam['job'](mode))
        self.assertIn('0.615 0.343',cam['job']('photos'))
        self.assertIn('wait 27 tap 0.50 0.928',cam['job']('library'))
        self.assertEqual(cam['job']('record').count('tap 0.50 0.828'),3)

    def test_commands(self):
        with camera_kit():
            self.check_commands()

    def check_commands(self):
        for mode in ('probe','photos','library','viewer','record','manual'):
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as work:
                d=Path(work)
                writable=mode in ('record','manual')
                (d/'root.apfs').write_bytes(b'test')
                cam['pack'](d,mode,writable,1 if mode=='manual' else 0)
                line=(d/'bootargs.txt').read_text().strip()
                self.assertLessEqual(len(line)+124,1023)
                args=line.split()
                for key in ('ufs_write','ufs_native','var_store','loader_return_after'):
                    self.assertEqual(sum(a.startswith(key+'=') for a in args),1)
                self.assertIn('ufs_write='+str(int(writable)),args)
                self.assertIn('ufs_native=0',args)
                self.assertIn('var_store=1',args)
                if mode=='manual':
                    for arg in ('gallery=2','ftm5_ramlog=1','ftm5_probe=2','ftm5_panel=1','ftm5_pmic=1',
                                'ftm5_pins=1','ftm5_scl=2','ftm5_boost=1','touchscreen=1'):
                        self.assertIn(arg,args)

    def test_commit(self):
        a,b,c=[dict(generation=i) for i in range(262,265)]
        self.assertEqual(session['confirm']([{},a],[b,a]),263)
        self.assertEqual(session['confirm']([b,a],[b,c]),264)
        for wrong in ([{},a],[c,a],[b,c]):
            with self.assertRaises((ValueError,RuntimeError)):
                session['confirm']([{},a],wrong)


if __name__=='__main__':
    unittest.main()
