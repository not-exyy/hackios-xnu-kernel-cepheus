#!/usr/bin/env python3
"""Run the C database inventory on a host fixture and validate Mi 9 DTB wiring."""
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
api = runpy.run_path(str(HERE / "venus-power.py"))
platform = api["platform"]
VIDC, PIL = platform["VIDC"], platform["PIL"]


class VenusPower(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.blob = platform["loader_dtb"]()

    def setUp(self):
        self.tree = platform["parse_dtb"](self.blob)

    def test_inventory(self):
        board = HERE.parents[2] / "references/cepheus-darwin-nabu/drivers/board"
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "inventory"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                            "-I", board, HERE / "test-venus-power.c", "-o", binary], check=True)
            out = subprocess.check_output([binary], text=True)
        self.assertTrue(api["inventory"](out)["metadata_valid"])
        for bad in ("", out + out, out.replace("bcm=MM3", "bcm=SH0"), out.replace("mmio=0", "mmio=1"),
                    out.replace("ge64_index=2", "ge64_index=8"), out.replace("0x50004", "0x50000"),
                    out.replace("arc=mx.lvl", "bcm=mx.lvl"), out.replace("cmd_db_bytes=560", "cmd_db_bytes=2")):
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    api["inventory"](bad)
        report = api["inventory"](out.replace("invalid_mask=0", "invalid_mask=0x100"))
        self.assertFalse(report["metadata_valid"])
        self.assertEqual(report["invalid"], ["MM3"])

    def test_reset_and_clocks(self):
        report = api["inspect"](self.tree)
        self.assertEqual(list(report["reset_cbcr"].values()), ["0x10b02c", "0xab00850", "0x10b024", "0x10b028"])
        self.assertEqual(report["domains"], ["0xab00814", "0xab00874", "0xab008b4"])
        self.assertEqual(report["assert_all_then_wait_us"], [150, 250])
        self.assertEqual(report["reset_bit"], 2)

    @unittest.skipUnless(platform["STOCK"].exists(), "Missing merged cepheus-v2.dtb")
    def test_stock(self):
        self.assertEqual(api["inspect"](self.tree),
                         api["inspect"](platform["parse_dtb"](platform["STOCK"].read_bytes())))

    def test_changed_resources(self):
        gdsc = "/soc/qcom,gdsc@0xab00874"
        for path, key, wrong in (
            (VIDC, "reset-names", b"video_axi_reset\0"),
            (VIDC, "qcom,clock-configs", bytes(24)),
            (PIL, "qcom,core-freq", struct.pack(">I", 240000000)),
            (PIL, "qcom,msm-bus,vectors-KBps", bytes(32)),
            (api["GCC"], "reg", bytes(8)),
            (api["VIDEO"], "clock-names", b"ahb_clk\0"),
            (gdsc, "qcom,support-hw-trigger", None),
            (gdsc, "vdd_parent-supply", bytes(4)),
            (gdsc, "reg", struct.pack(">II", 0xab00814, 4)),
            (gdsc, "clocks", bytes(8)),
            ("/soc/rpmh-regulator-mxlvl", "pm8150l_s4_mmcx_sup_level-parent-supply", None),
            ("/soc/ad-hoc-bus/mas-qxm-venus0", "qcom,connections", None),
            ("/soc/ad-hoc-bus/bcm-sn3", "qcom,bcm-name", b"MC0\0"),
            ("/soc/ad-hoc-bus/slv-qhs-venus-cfg", "mmcx-supply", bytes(4)),
        ):
            with self.subTest(path=path, key=key):
                n = self.tree.find(path)
                original = n.props.copy()
                if wrong is None:
                    del n.props[key]
                else:
                    n.props[key] = wrong
                with self.assertRaises(ValueError):
                    api["inspect"](self.tree)
                n.props = original


if __name__ == "__main__":
    unittest.main()
