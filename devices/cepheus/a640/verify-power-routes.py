#!/usr/bin/env python3
"""Inspect the archived cepheus EFI RPMh READ entry and the stock GPU power graph."""
import argparse
import hashlib
import struct
import subprocess
import sys
from pathlib import Path

EFI_SHA = "7e11a0709393589cea8fade24378d36676ea9ef7ca6de51275c77705b5e4ed5d"
DTB_SHA = "e763ea42a69c53c21d0bb720dbe8372d7647bf585b9064e1320739b86fb2ba9c"


def require(value, message):
    if not value:
        raise ValueError(message)


def checked_file(path, digest):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == digest, f"{path}: unexpected SHA-256")
    return data


def check_read_slot(path):
    pe = checked_file(path, EFI_SHA)
    header = struct.unpack_from("<I", pe, 0x3c)[0]
    require(pe[header:header + 4] == b"PE\0\0", "expected PE signature")
    machine, nsections = struct.unpack_from("<HH", pe, header + 4)
    optsize = struct.unpack_from("<H", pe, header + 20)[0]
    opt = header + 24
    require(machine == 0xaa64 and struct.unpack_from("<H", pe, opt)[0] == 0x20b, "expected AArch64 PE32+")
    base = struct.unpack_from("<Q", pe, opt + 24)[0]
    sections = {}
    for i in range(nsections):
        pos = opt + optsize + i * 40
        name = pe[pos:pos + 8].rstrip(b"\0")
        _, rva, length, offset = struct.unpack_from("<4I", pe, pos + 8)
        sections[name] = (rva, length, offset)

    def read(name, rva, size):
        start, length, offset = sections[name]
        delta = rva - start
        require(0 <= delta <= length - size, "expected RVA inside its section")
        return pe[offset + delta:offset + delta + size]

    table = 0xe0f8
    revision, = struct.unpack("<Q", read(b".data", table, 8))
    require(revision == 0x10001, "unexpected EFI_RPMH_PROTOCOL revision")
    slot, = struct.unpack("<Q", read(b".data", table + 18 * 8, 8))
    stub = read(b".text", slot - base, 8)
    # A64 mov x0, #0x8000000000000003 ; ret. This fixed-size entry has
    # no loads, stores or calls. Source correspondence is documented separately.
    require(stub == bytes.fromhex("e00b41b2 c0035fd6"), "unexpected RPMh READ implementation")
    print(f"RX2 RPMh {revision:#x}, READ slot +0x90 -> RVA {slot-base:#x}: EFI_UNSUPPORTED")


def check_dtb(path):
    checked_file(path, DTB_SHA)

    def prop(kind, node, name):
        value = subprocess.check_output(["fdtget", "-t", kind, path, node, name], text=True).split()
        return [int(x, 16) for x in value] if kind == "x" else value

    apps = "/soc/mailbox@18220000"
    display = "/soc/mailbox@af20000"
    gpucc = "/soc/qcom,gpucc"
    gmu = "/soc/qcom,gmu@0x2C6A000"
    gdsc = "/soc/qcom,gdsc@0x2c9106c"
    require(prop("x", apps, "qcom,drv-id") == [2] and
            prop("x", display, "qcom,drv-id") == [0], "unexpected apps/display RSC IDs")
    require(prop("x", gmu, "reg") == [0x2c6a000, 0x30000, 0xb290000, 0x10000, 0xb490000, 0x10000] and
            prop("s", gmu, "reg-names") == ["kgsl_gmu_reg", "kgsl_gmu_pdc_cfg", "kgsl_gmu_pdc_seq"],
            "unexpected GMU/PDC regions")
    require(prop("x", gmu, "vddcx-supply") == prop("x", gdsc, "phandle"), "GMU CX GDSC mismatch")
    supplies = {}
    for rail, number in (("cx", 6), ("mx", 4)):
        root = f"/soc/rpmh-regulator-{rail}lvl"
        node = f"{root}/regulator-pm8150l-s{number}-level"
        supplies[rail] = prop("x", node, "phandle")
        require(prop("s", root, "compatible") == ["qcom,rpmh-arc-regulator"] and
                prop("s", root, "qcom,resource-name") == [rail + ".lvl"] and
                prop("x", root, "mboxes") == prop("x", apps, "phandle") + [0] and
                prop("x", gpucc, f"vdd_{rail}-supply") == supplies[rail] and
                prop("x", node, "qcom,set") == [3], "unexpected " + rail + " regulator binding")
    require(prop("x", gdsc, "vdd_parent-supply") == supplies["cx"] and
            prop("x", "/soc/rpmh-regulator-cxlvl", "pm8150l_s6_level-parent-supply") == supplies["mx"],
            "unexpected parent rails")
    print("DTB: GMU -> GPU CX GDSC -> cx.lvl -> mx.lvl; GPUCC CX/MX -> APPS DRV2")
    print("DTB: GPU-owned PDC cfg/seq at 0xb290000/0xb490000; display RSC is separate")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("efi", type=Path)
    parser.add_argument("dtb", type=Path)
    args = parser.parse_args()
    try:
        check_read_slot(args.efi)
        check_dtb(args.dtb)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
