#!/usr/bin/env python3
"""Offline regression checks for the two renewable A640 kits. Never boots a device."""
import json
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent
proof = runpy.run_path(str(HERE / "check-interactive.py"))
pack = proof["api"]["dcvs"]["helpers"]["kit"]
base = pack["INPUT"]
normal = base / "a640-interactive-ro-kit"
replay = base / "a640-interactive-replay-ro-kit"


class TestInteractive(unittest.TestCase):
    def test_artifacts(self):
        apfs = runpy.run_path(str(HERE.parents[1] / "prepare-clock-root.py"))
        for kit, private in ((normal, False), (replay, True)):
            with self.subTest(kit=kit.name):
                manifest = json.loads((kit / "manifest.json").read_bytes())
                args = manifest["bootargs"]
                self.assertIs(manifest["automatic_ui_input"], False)
                self.assertIs(manifest["interactive_gpu"], True)
                self.assertIs(manifest["continuous_session"], True)
                self.assertEqual(private, "input_replay" in manifest)
                self.assertEqual(private, "a640_replay=1" in args.split())
                self.assertLessEqual(len(("loader_return_after=0 epoch=9999999999 " + args).encode()) + 124, 1023)
                self.assertTrue({"a640_interactive=1", "ufs_write=0", "gpu_lease_renew=1",
                                 "a640_touch_boost=1", "thermal=2"} <= set(args.split()))
                self.assertFalse(any(arg.startswith(("a640_bench=", "a640_dcvs=", "a640_soak=",
                                                     "a640_physical=", "loader_return_after=")) for arg in args.split()))
                kernel = proof["proofs"]["checked"](kit / "kernel.macho", manifest["files"]["kernel.macho"])
                self.assertEqual(private, b"nabu-replay:" in kernel)
                self.assertEqual(private, b"a640_replay" in kernel)
                rc = apfs["read_root"](kit / "root.apfs")["/etc/rc"].data
                self.assertNotIn(b"rwtouch", rc)
                self.assertTrue(rc.endswith(b"exec /sbin/launchd.darwin\n"))
                record = json.loads((kit / "bt-root.json").read_bytes())
                self.assertEqual(pack["digest"](rc), record["rc_sha256"])
                self.assertEqual(record["root_sha256"], manifest["files"]["root.apfs"]["sha256"])
                subprocess.run([sys.executable, HERE.parents[1] / "a640/run-metal.py", "--show", "--candidate",
                                kit / "launcher.json"], check=True, stdout=subprocess.DEVNULL)

    def test_launcher_requires_live_thermal_and_gpu(self):
        verify = runpy.run_path(str(HERE.parents[1] / "a640/run-metal.py"))["verify_touch_gpu"]
        lines = ["nabu-interactive: baseline seq=6 row=1 index=3 measured_hz=257000000",
                 "nabu-bw: table levels=12 ack=0x110303 echo=0x20a003 verdict=0 rpmh=0xf11",
                 "adreno-native: runtime adopted touchscreen=1 RPMh handoff serialized",
                 "thermal: cepheus panel cap enabled", "ftm5: Linux probe ready"]
        log = "\n".join(lines)
        self.assertEqual(verify(log), 257000000)
        for marker in lines:
            with self.assertRaises(RuntimeError):
                verify(log.replace(marker, ""))
        for marker in ("nabu-replay: armed", "nabu-interactive: failed", lines[0]):
            with self.assertRaises(RuntimeError):
                verify(log + "\n" + marker)

    def test_private_indices_do_not_relax_physical_time(self):
        model = proof["src"]["model"]["expected"]
        track = [(1, 0, 100, 100, 10), (2, 0, 101, 100, 11),
                 (2, 0, 102, 100, 11), (3, 0, 102, 100, 20)]
        for opts in ({}, {"replay_moves": True}, {"indexed_quiet_moves": {2}}):
            with self.assertRaises(ValueError):
                model(track, **opts)
        expected = model(track, replay_moves=True, indexed_quiet_moves={2})
        self.assertEqual(expected, ([0]*4, [(10, None)]))
        for kind in (1, 3):
            with self.assertRaises(ValueError):
                model(track[:2] + [(kind, 0, 102, 100, 11)], replay_moves=True, indexed_quiet_moves={2})


if __name__ == "__main__":
    unittest.main()
