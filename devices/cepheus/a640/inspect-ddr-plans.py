#!/usr/bin/env python3
"""Print the MC and SHUB plans in the stock Mi 9 V12.5.1.0.RFAMIXM XBL_CONFIG."""

import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path


IMAGE_SHA256 = "5c654d63b31d3aa9aa25be24b1a037d1d0eebe00094b73d2f760c6f9b971d1ef"
FREQ_STATE = struct.Struct("<B3xIIB3x5I3Bx")


def load_catalog(image):
    # The ELF program header and CFGL sizes below belong to the pinned image.
    phoff = struct.unpack_from("<Q", image, 32)[0]
    phsize, phcount = struct.unpack_from("<HH", image, 54)
    segments = [struct.unpack_from("<IIQQQQQQ", image, phoff + i * phsize)
                for i in range(phcount)]
    base = segments[2][2]
    signature, major, minor, count, size = struct.unpack_from("<4sBBHI", image, base)
    if (signature, major, minor, count, size) != (b"CFGL", 1, 1, 6, segments[2][5]):
        raise ValueError("unexpected CFGL catalog")
    result = {}
    pos = base + 12
    for segment in segments[3:]:
        flags, offset, length, name_length = struct.unpack_from("<IIII", image, pos)
        name = image[pos + 16:pos + 16 + name_length].decode("ascii")
        if flags or (base + offset, length) != (segment[2], segment[5]):
            raise ValueError(f"CFGL and ELF disagree for {name}")
        result[name] = image[base + offset:base + offset + length]
        pos += 16 + (name_length + 7) // 8 * 8
    if len(result) != count or pos != base + size:
        raise ValueError("incorrect CFGL entry count or extent")
    return result


def decode_plan(data, offset, count):
    rows = []
    for index in range(count):
        idx, khz, period, enabled, mode, cx, mx, vdda, _, _, _, _ = (
            FREQ_STATE.unpack_from(data, offset + index * FREQ_STATE.size)
        )
        if idx != index or enabled not in (0, 1) or mode not in (0, 1, 255):
            raise ValueError(f"unexpected FREQ_STATE at index {index}")
        if khz and abs(period - 1_000_000_000 // khz) > 1:
            raise ValueError(f"clock period disagrees with {khz} kHz")
        if index == 0 and (khz, cx, mx) != (0, 0, 0):
            raise ValueError("unexpected collapse row")
        rows.append(dict(index=index, kHz=khz, enabled=bool(enabled), cx=cx, mx=mx,
                         vdda=vdda))
    return rows


def compare_mc(plans):
    active = [
        {row["kHz"]: row for row in plan["mc"] if row["enabled"] and row["kHz"]}
        for plan in plans.values()
    ]
    common = sorted(set.intersection(*(set(rows) for rows in active)))
    result = dict(common_enabled_kHz=common)
    for key, min_cx, min_mx in (("hfi", 64, 128), ("mol", 64, 256)):
        first = next((khz for khz in common if all(
            rows[khz]["cx"] >= min_cx and rows[khz]["mx"] >= min_mx for rows in active
        )), None)
        result[key] = dict(min_cx=min_cx, min_mx=min_mx, first_common_kHz=first)
    return result


def inspect(path):
    image = path.read_bytes()
    digest = hashlib.sha256(image).hexdigest()
    if digest != IMAGE_SHA256:
        raise ValueError(f"expected Mi 9 V12.5.1.0.RFAMIXM XBL_CONFIG, got {digest}")
    catalog = load_catalog(image)
    plans = {}
    for name, dcb in catalog.items():
        if not name.endswith("_dcb.bin"):
            continue
        # Third DCB directory entry describes AOP parameters on this image.
        start, length = struct.unpack_from("<HH", dcb, 16)
        if length != 985 or start + length > len(dcb):
            raise ValueError(f"unexpected AOP parameters in {name}")
        mc_end = start + 13 * FREQ_STATE.size
        shub_end = mc_end + 8 * FREQ_STATE.size
        plans[name] = {
            "dcb_sha256": hashlib.sha256(dcb).hexdigest(),
            "aop_params_offset": start,
            "table_crc32": {"mc": f"{zlib.crc32(dcb[start:mc_end]):08x}",
                            "shub": f"{zlib.crc32(dcb[mc_end:shub_end]):08x}"},
            "mc": decode_plan(dcb, start, 13),
            "shub": decode_plan(dcb, start + 13 * FREQ_STATE.size, 8),
        }
    if len(plans) != 4:
        raise ValueError("expected four DCB configurations")
    return dict(image_sha256=digest, catalog=list(catalog), plans=plans,
                comparison=compare_mc(plans))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xbl_config", type=Path)
    parser.add_argument("--phone-result", type=Path, help="Compare both table CRCs with verified SMEM evidence")
    args = parser.parse_args()
    try:
        report = inspect(args.xbl_config)
        if args.phone_result:
            result = json.loads(args.phone_result.read_bytes())
            diagnostic = result.get("diagnostic", {})
            if (result.get("evidence_verified") is not True or diagnostic.get("stage") != "ddr-smem-v11"
                    or diagnostic.get("verdict") != "ddr_smem_fingerprints_read"):
                raise ValueError("expected a verified DDR SMEM v1.1 fingerprint result")
            observed = diagnostic.get("table_crc32")
            matches = [name for name, plan in report["plans"].items() if plan["table_crc32"] == observed]
            if not matches:
                raise ValueError("no stock table pair matches both observed CRCs")
            report["matching_dcb"] = matches
        print(json.dumps(report, indent=2))
    except (ValueError, OSError, struct.error) as error:
        parser.exit(1, f"{error}\n")
