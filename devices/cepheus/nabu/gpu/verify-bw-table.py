#!/usr/bin/env python3
"""Check Mi 9 IB targets against the physical device tree, without issuing bus votes."""
from hashlib import sha256
import json
from pathlib import Path
import runpy
import struct
import sys

HERE = Path(__file__).resolve().parent
DTB = HERE.parents[3] / "build/cepheus-a640-evidence/inventory/physical-dt/cepheus-v2.dtb"
PIN = "e763ea42a69c53c21d0bb720dbe8372d7647bf585b9064e1320739b86fb2ba9c"
GPU = "/soc/qcom,kgsl-3d0@2C00000"
GMU = "/soc/qcom,gmu@0x2C6A000"

# DDR instantaneous bandwidth in decimal kB/s, indexed by qcom,bus-freq.
# These are DT targets, not encoded BCM votes or measured throughput.
IB = [0, 795000, 1195000, 1799000, 2183000, 2719000, 3067000, 4063000,
      5407000, 6215000, 7211000, 8363000]
BW = [0, 3, 4, 6, 9, 11]
HZ = [0, 257000000, 345000000, 427000000, 499200000, 585000000]

# Each bin lists (frequency Hz, nominal bus index, minimum, maximum)
# in KGSL reg order. The 675 MHz row is exclusive to bin 1.
BINS = (
    [(585000000, 11, 11, 11), (499200000, 9, 8, 11), (427000000, 6, 5, 9),
     (345000000, 3, 3, 5), (257000000, 3, 2, 4), (0, 0, 0, 0)],
    [(675000000, 11, 11, 11), (585000000, 10, 9, 11), (499200000, 9, 8, 11),
     (427000000, 6, 5, 9), (345000000, 4, 3, 5), (257000000, 3, 2, 4), (0, 0, 0, 0)],
)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def verify_nodes(nodes):
    def cells(path, prop):
        raw = nodes.get(path, {}).get(prop)
        require(raw and len(raw) % 4 == 0, f"{path} missing or invalid {prop}")
        return [v for v, in struct.iter_unpack(">I", raw)]

    def one(path, prop):
        values = cells(path, prop)
        require(len(values) == 1, f"{path} expected a single {prop}")
        return values[0]

    def children(path, prefix, count):
        names = [f"{path}/{prefix}{i}" for i in range(count)]
        found = {p for p in nodes if p.rpartition("/")[0] == path}
        require(found == set(names), f"Unexpected children of {path}")
        return names

    def vectors(path, name, target, expected):
        require(nodes.get(path, {}).get("qcom,msm-bus,name") == name, f"Unexpected bus at {path}")
        require(one(path, "qcom,msm-bus,num-paths") == 1 and
                one(path, "qcom,msm-bus,num-cases") == len(expected), f"Invalid bus dimensions at {path}")
        raw = cells(path, "qcom,msm-bus,vectors-KBps")
        require(raw == [v for ib in expected for v in (0x1a, target, 0, ib)], f"Bus vectors mismatch at {path}")

    vectors(GPU, b"grp3d\0", 0x200, IB)
    vectors(GMU, b"cnoc\0", 0x2734, [0, 100])
    gmup = children(GMU + "/qcom,gmu-pwrlevels", "qcom,gmu-pwrlevel@", 2)
    require([(one(p, "reg"), one(p, "qcom,gmu-freq")) for p in gmup] == [(0, 0), (1, 200000000)],
            "Unexpected GMU frequency table")

    bins = []
    groups = children(GPU + "/qcom,gpu-pwrlevel-bins", "qcom,gpu-pwrlevels-", 2)
    for index, group in enumerate(groups):
        require(one(group, "qcom,speed-bin") == index, f"Invalid bin at {group}")
        rows = {}
        for reg, path in enumerate(children(group, "qcom,gpu-pwrlevel@", len(BINS[index]))):
            row = tuple(one(path, "qcom," + key) for key in ("gpu-freq", "bus-freq", "bus-min", "bus-max"))
            require(one(path, "reg") == reg and row == BINS[index][reg], f"Power row mismatch at {path}")
            hz, nominal, low, high = row
            require(hz not in rows and 0 <= low <= nominal <= high < len(IB), f"Invalid range at {path}")
            rows[hz] = (nominal, low, high)
        bins.append(rows)

    common = sorted(bins[0].keys() & bins[1].keys())
    require(common == HZ and len(BW) == len(common), "Unexpected common frequency profile")
    result = []
    for level, hz in enumerate(common):
        nominal, low, high = zip(*(group[hz] for group in bins))
        # Prefer the higher of the two nominal indices only if BOTH bins allow it.
        index = max(nominal)
        require(max(low) <= index <= min(high) and BW[level] == index, f"Invalid common BW at {hz} Hz")
        result.append(dict(level=level, hz=hz, nominal=list(nominal), minimum=max(low), maximum=min(high),
                           bw_index=index, ib_kBps=IB[index]))
    return result


def verify_dtb():
    try:
        blob = DTB.read_bytes()
        require(sha256(blob).hexdigest() == PIN, "Unexpected physical Mi 9 DTB SHA-256")
        tree = runpy.run_path(str(HERE.parent / "wifi/check_dtb.py"))["tree"]
        rows = verify_nodes(tree(blob))
    except (OSError, KeyError, IndexError, struct.error) as error:
        raise ValueError(f"Cannot verify Mi 9 bandwidth table: {error}") from error
    return dict(dtb_sha256=PIN, ib_kBps=IB.copy(), gpu=rows, gmu_hz=[0, 200000000], cnoc_ib_kBps=[0, 100])


if __name__ == "__main__":
    try:
        print(json.dumps(verify_dtb(), indent=2))
    except ValueError as error:
        sys.exit(str(error))
