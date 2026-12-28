#!/usr/bin/env python3
"""Exercise the actual Mi 9 RAM loader DTB and mutated copies in memory."""
from pathlib import Path
import runpy
import struct
import unittest


api = runpy.run_path(str(Path(__file__).with_name("venus-platform.py")))
VIDC, PIL = api["VIDC"], api["PIL"]
CONTEXT = VIDC + "/non_secure_cb"
REGION = "/reserved-memory/pil_video_region"


def words(*values):
    return struct.pack(f">{len(values)}I", *values)


class VenusPlatform(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.blob = api["loader_dtb"]()

    def setUp(self):
        self.tree = api["parse_dtb"](self.blob)

    def test_ram_loader(self):
        report = api["inspect"](self.tree)
        self.assertEqual(report["firmware"]["pas_id"], 9)
        self.assertEqual(report["firmware"]["reserved"]["end_exclusive"], "0x97b00000")
        self.assertEqual(report["smmu"], {"base": "0x15000000", "stream_id": "0x2300",
                         "stream_mask": "0x60", "iova_start": "0x25800000", "iova_end_exclusive": "0xe0000000"})

    @unittest.skipUnless(api["STOCK"].exists(), "No local merged MIUI tree")
    def test_stock(self):
        stock = api["parse_dtb"](api["STOCK"].read_bytes())
        self.assertEqual(api["inspect"](self.tree), api["inspect"](stock))

    def test_changed_resources(self):
        smmu = self.tree.find(CONTEXT).cell("iommus")
        for path, key, wrong in (
            (PIL, "qcom,pas-id", words(13)),
            (PIL, "memory-region", words(smmu)),
            (REGION, "reg", words(0, 0x97600000, 0, 0x400000)),
            (REGION, "no-map", None),
            (CONTEXT, "qcom,secure-context-bank", b""),
            (CONTEXT, "iommus", words(smmu, 0x1300, 0x60)),
            (CONTEXT, "iommus", words(smmu, 0x2300, 0)),
            (CONTEXT, "virtual-addr-pool", words(0x25800000, 0x10000000)),
            (VIDC, "interrupts", words(0, 174, 1)),
            (VIDC, "clocks", None),
            (VIDC, "reset-names", None),
            (VIDC, "cache-slices", words(1, 2, 1, 3)),
            (VIDC, "vcodec-supply", self.tree.find(VIDC).props["cvp-supply"]),
            (VIDC + "/venus_bus_ddr", "status", b"disabled\0"),
            (VIDC + "/venus_bus_ddr", "qcom,bus-slave", words(770)),
        ):
            with self.subTest(path=path, key=key, wrong=wrong):
                props = self.tree.find(path).props
                before = props.copy()
                if wrong is None:
                    del props[key]
                else:
                    props[key] = wrong
                with self.assertRaises(ValueError):
                    api["inspect"](self.tree)
                self.tree.find(path).props = before

    def test_reserved_overlap(self):
        extra = self.tree.find("/reserved-memory").child("other", create=True)
        extra.props["reg"] = words(0, 0x975ff000, 0, 0x2000)
        with self.assertRaisesRegex(ValueError, "overlaps other"):
            api["inspect"](self.tree)

    def test_stream_overlap(self):
        extra = self.tree.find("/soc").child("other", create=True)
        smmu = self.tree.find(CONTEXT).cell("iommus")
        # A second stream masks bit 0 and intersects Venus at 0x2320.
        extra.props["iommus"] = words(smmu, 0x200, 0, smmu, 0x2321, 1)
        with self.assertRaisesRegex(ValueError, "overlaps /soc/other"):
            api["inspect"](self.tree)


class VenusProbe(unittest.TestCase):
    # Synthetic output for parser tests only. No live hardware is involved.
    sample = """venus: probe=1 pil=0x97600000 bytes=5242880 xnu_range_pages=0 enabled=0
venus: PAS=9 query_rc=0 available=1 support_rc=0 supported=1
camera: unrelated message
venus: sid=0x2300 mask=0x60 matches=0 unused=4 slots=128
venus: MDT staging=1 loaded_bytes=1099864 private_ram=1
venus-session: private_queue=1 waits_for_peer=1 hardware=0
venus: HFI offline_selftest=0 dma=0 pas_start=0 hw_encoded=0
"""

    @classmethod
    def setUpClass(cls):
        cls.resources = api["inspect"](api["parse_dtb"](api["loader_dtb"]()))

    def test_survey(self):
        report = api["check_probe"](self.sample, self.resources)
        self.assertTrue(report["survey_passed"])
        self.assertFalse(report["hardware_encoding_verified"])
        self.assertFalse(report["device_memory_write_authorized"])
        self.assertEqual(report["observed"]["unused"], 4)

    def test_detached(self):
        new = self.sample.replace("venus: HFI", "venus-uc: queue_pages=768 private_table=1 installed=0\nvenus: HFI")
        self.assertTrue(api["check_probe"](new, self.resources, True)["survey_passed"])
        for bad in (self.sample, new.replace("768", "767"), new.replace("installed=0", "installed=1"),
                    new.replace("waits_for_peer=1", "waits_for_peer=0")):
            self.assertFalse(api["check_probe"](bad, self.resources, True)["survey_passed"])

    def test_reject_incomplete_or_mixed_runs(self):
        lines = self.sample.splitlines()
        for log in ("", self.sample * 2, "\n".join(lines[:4] + ["venus: no staging RAM"]),
                    "\n".join(lines[:3] + lines[4:]), "\n".join(reversed(lines)),
                    self.sample + "venus: unknown=1"):
            with self.subTest(log=log):
                self.assertFalse(api["check_probe"](log, self.resources)["survey_passed"])

    def test_reject_failed_checks(self):
        for old, new in (("xnu_range_pages=0", "xnu_range_pages=1"), ("available=1", "available=0"),
                         ("support_rc=0", "support_rc=-12"), ("supported=1", "supported=0"),
                         ("0x2300", "0x1300"), ("matches=0", "matches=1"), ("unused=4", "unused=129"),
                         ("unused=4", "unused=0"), ("loaded_bytes=1099864", "loaded_bytes=0"),
                         ("staging=1", "staging=0"), ("offline_selftest=0", "offline_selftest=-2"),
                         ("dma=0", "dma=1"), ("pas_start=0", "pas_start=1"), ("hw_encoded=0", "hw_encoded=1")):
            with self.subTest(new=new):
                report = api["check_probe"](self.sample.replace(old, new), self.resources)
                self.assertFalse(report["survey_passed"])
                self.assertTrue(report["errors"])


if __name__ == "__main__":
    unittest.main()
