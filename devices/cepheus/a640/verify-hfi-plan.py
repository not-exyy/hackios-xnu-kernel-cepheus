#!/usr/bin/env python3
"""Compare a Mi 9 PERF_TABLE log with its source DTB and its recorded ARC levels."""
import argparse
import hashlib
import re
import subprocess
import shutil
import struct
import runpy
from functools import cache
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("dtb", type=Path)
parser.add_argument("log", type=Path, nargs="?")
args = parser.parse_args()


def require(condition, message):
    if not condition:
        raise SystemExit(message)


@cache
def local_tree():
    # The macOS host may have no dtc installation. Use the same binary reader
    # as the WCN3990 board check, restricted to this pinned input file.
    reader = Path(__file__).resolve().parents[1] / "nabu/wifi/check_dtb.py"
    return runpy.run_path(str(reader))["tree"](args.dtb.read_bytes())


def prop(*argv):
    if shutil.which("fdtget"):
        return subprocess.check_output(["fdtget", *argv], text=True).split()
    tree = local_tree()
    if argv[:2] == ("-l", args.dtb):
        prefix = argv[2] + "/"
        return [p[len(prefix):] for p in tree if p.startswith(prefix) and "/" not in p[len(prefix):]]
    require(argv[:3] == ("-t", "x", args.dtb), "Unsupported DTB access")
    data = tree[argv[3]][argv[4]]
    return [format(n, "x") for n, in struct.iter_unpack(">I", data)]


def cells(node, name):
    return [int(word, 16) for word in prop("-t", "x", args.dtb, node, name)]


require(hashlib.sha256(args.dtb.read_bytes()).hexdigest() ==
        "e763ea42a69c53c21d0bb720dbe8372d7647bf585b9064e1320739b86fb2ba9c", "Unexpected reference DTB")
gpu = "/soc/qcom,kgsl-3d0@2C00000"
opp = "/soc/gpu_opp_table_v2"
require(cells(gpu, "operating-points-v2") == cells(opp, "phandle"), "GPU OPP phandle mismatch")
levels = {0: 0}
for entry in prop("-l", args.dtb, opp):
    path = f"{opp}/{entry}"
    high, hz = cells(path, "opp-hz")
    require(high == 0 and hz % 1000 == 0, f"Unexpected frequency at {path}")
    levels[hz // 1000] = cells(path, "opp-microvolt")[0] - 1
bins = []
bin_node = f"{gpu}/qcom,gpu-pwrlevel-bins"
for group in prop("-l", args.dtb, bin_node):
    path = f"{bin_node}/{group}"
    bins.append({cells(f"{path}/{entry}", "qcom,gpu-freq")[0] // 1000 for entry in prop("-l", args.dtb, path)})
require(len(bins) == 2, "Unexpected speed bins")
gpu_opps = [(khz, levels[khz]) for khz in sorted(set.intersection(*bins))]
require(gpu_opps == [(0, 0), (257000, 64), (345000, 128), (427000, 192),
                     (499200, 224), (585000, 256)], "Common OPP profile changed")
gmu = "/soc/qcom,gmu@0x2C6A000/qcom,gmu-pwrlevels"
require(sorted(cells(f"{gmu}/{entry}", "qcom,gmu-freq")[0] for entry in prop("-l", args.dtb, gmu)) ==
        [0, 200000000], "Unexpected GMU frequencies")
print(f"DTB confirmed. Common GPU (kHz, VLVL): {gpu_opps}; GMU: off, 200000 kHz.")
if not args.log:
    raise SystemExit(0)

log = args.log.read_text(errors="replace")
rails = {}
for name, expected_count, address in [("gfx", 11, "30050"), ("cx", 8, "30000"), ("mx", 8, "30010")]:
    require(f"ARC {name}.lvl at 0x{address}: {expected_count} levels, highest 416" in log,
            f"Reference device {name} command database changed")
    pairs = [(int(i), int(value)) for i, value in re.findall(
        rf"A640 HFI ARC {name}\.lvl\[(\d+)\]=(\d+)", log)]
    require([i for i, _ in pairs] == list(range(expected_count)), f"Incomplete/repeated {name} vector")
    values = [value for _, value in pairs]
    require(values[0] == 0 and values[-1] == 416 and min(values[1:]) > 0 and
            sorted(values) == values, f"Malformed {name} levels")
    rails[name] = values
for engine, name, opps in [("GPU", "gfx", gpu_opps), ("GMU", "cx", [(0, 0), (200000, 48)])]:
    suffix = r" acd=0x([0-9a-f]+)" if engine == "GPU" else ""
    rows = re.findall(rf"A640 HFI {engine}\[(\d+)\] kHz=(\d+) required=(\d+) vote=0x([0-9a-f]+){suffix}", log)
    require(len(rows) == len(opps), f"Incomplete/repeated {engine} rows")
    for i, ((khz, required), (index, frequency, corner, packed, *acd)) in enumerate(zip(opps, rows)):
        primary = next(k for k, level in enumerate(rails[name]) if level >= required)
        chosen = rails[name][primary]
        mx = next((k for k, level in enumerate(rails["mx"]) if level >= chosen), len(rails["mx"]) - 1)
        require((int(index), int(frequency), int(corner), int(packed, 16)) ==
                (i, khz, required, chosen * 65536 + mx * 256 + primary), f"Unexpected {engine}[{i}]")
        require(not acd or int(acd[0], 16) == 0xffffffff, f"Unexpected ACD {engine}[{i}]")
require(log.count("6 GPU, 2 GMU, 59 words; unsent") == 1, "Missing or repeated completed plan")
print("Confirmed 27 recorded ARC levels, 6 GPU rows and 2 GMU rows against DTB and live level indices.")
