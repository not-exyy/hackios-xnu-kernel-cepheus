#!/usr/bin/env python3
"""Verify the SM8150 v2 Venus resources in the Mi 9 RAM loader, offline.

The loader's input DTB describes reservations and routing. ABL can modify it.
This check makes no claim about live ownership, PAS authentication or readiness
to do DMA. It never opens a device or changes a boot image.
"""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]
LIB = TOP / "references/cepheus-darwin-nabu/boot/opencore/Library"
STOCK = TOP / "build/cepheus-a640-stock/cepheus-v2.dtb"
VIDC = "/soc/qcom,vidc@aa00000"
PIL = "/soc/qcom,venus@aae0000"
parse_dtb = runpy.run_path(str(LIB / "OcDeviceTreeLib.py"))["parse_dtb"]


def require(ok, message):
    if not ok:
        raise ValueError(message)


def loader_dtb():
    # Use the same seed pin as pack-kit. Only the manifest and the RAM loader
    # are needed here. Do not rely on an adjacent, possibly stale DTB file.
    kit = runpy.run_path(str(HERE / "pack-kit.py"))
    profile = json.loads(kit["PROFILE"].read_bytes())
    seed = TOP / profile["kit"]
    data = (seed / "manifest.json").read_bytes()
    require(sha256(data).hexdigest() == profile["manifest_sha256"] == kit["REFERENCE"],
            "OpenDuet manifest mismatch")
    proof = json.loads(data)["openduet"]
    image = (seed / "cepheus-ufs-loader.img").read_bytes()
    require(proof["ram_load_only"] and proof["storage"] == "read-only"
            and sha256(image).hexdigest() == proof["sha256"]["boot_image"], "RAM loader mismatch")
    dtb = runpy.run_path(str(LIB / "OcBootImageLib.py"))["stock_dtbs"](image)
    require(sha256(dtb).hexdigest() == proof["sha256"]["board_dtb"], "Loader DTB mismatch")
    return dtb


def cells(node, key, *expected):
    values = node.cells(key)
    require(values == list(expected), f"{node.name}/{key} has unexpected cells {values}")
    return values


def names(node, key, expected):
    values = node.strings(key)
    require(values == expected.split(), f"Unexpected {node.name}/{key}")
    return values


def check_memory(reserved, region):
    # OpenDuet removes ranges from direct /reserved-memory children with reg.
    # The stock tree adds an @address suffix to pil_video_region.
    require(region in reserved.children and region.name.split("@")[0] == "pil_video_region"
            and region.props.get("no-map") == b"" and "reusable" not in region.props,
            "Expected an exclusive no-map pil_video_region")
    _, base, _, size = cells(region, "reg", 0, 0x97600000, 0, 0x500000)
    for other in reserved.children:
        if other is region or "reg" not in other.props:
            continue
        ranges = other.regs()
        require(ranges, f"Malformed reserved memory range {other.name}")
        for start, length in ranges:
            require(not length or start >= base + size or start + length <= base,
                    f"Venus firmware overlaps {other.name}")
    return {"start": hex(base), "size": hex(size), "end_exclusive": hex(base + size)}


def check_iommu(tree, providers, context):
    require(context.string("label") == "venus_ns" and "qcom,secure-context-bank" not in context.props,
            "Expected the Venus non-secure context")
    values = context.cells("iommus")
    require(len(values) == 3 and values[1:] == [0x2300, 0x60], "Unexpected v2 Venus SID or mask")
    handle, sid, mask = values
    smmu = providers.get(handle)
    require(smmu and smmu.enabled() and "qcom,qsmmu-v500" in smmu.compatible(), "Invalid apps SMMU")
    cells(smmu, "#iommu-cells", 2)
    cells(smmu, "reg", 0x15000000, 0x100000, 0x15182000, 0x20)
    base, size = cells(context, "virtual-addr-pool", 0x25800000, 0xba800000)
    # Masked bits are don't-care on both streams. Check the secure contexts
    # and all other clients of this SMMU, also when a node has several SIDs.
    for path, node in tree.walk():
        if node is context or "iommus" not in node.props:
            continue
        spec = node.cells("iommus")
        require(spec, f"Malformed {path}/iommus")
        while spec:
            provider = providers.get(spec[0])
            count = provider and provider.cell("#iommu-cells")
            require(count and len(spec) > count, f"Unknown or truncated IOMMU specifier at {path}")
            if provider is smmu:
                require((spec[1] ^ sid) & ~(mask | spec[2]), f"Venus stream overlaps {path}")
            spec = spec[1 + count:]
    return {"base": hex(smmu.cell("reg")), "stream_id": hex(sid), "stream_mask": hex(mask),
            "iova_start": hex(base), "iova_end_exclusive": hex(base + size)}


def inspect(tree):
    cells(tree, "qcom,msm-id", 339, 0x20000)
    providers = {}
    for path, device in tree.walk():
        if "phandle" in device.props:
            handle = device.cell("phandle")
            require(handle and handle not in providers, f"Invalid or duplicate phandle at {path}")
            providers[handle] = device

    def node(path, compatible=None):
        found = tree.find(path)
        require(found and found.enabled() and (not compatible or compatible in found.compatible()),
                f"Missing, disabled or incompatible {path}")
        return found

    def linked(device, prop):
        handles = device.cells(prop)
        target = providers.get(handles[0]) if len(handles) == 1 else None
        require(target and target.enabled(), f"Invalid {device.name}/{prop} reference")
        return target

    soc = node("/soc")
    reserved = node("/reserved-memory")
    for parent, width in ((soc, 1), (reserved, 2)):
        cells(parent, "#address-cells", width)
        cells(parent, "#size-cells", width)
    pil = node(PIL, "qcom,pil-tz-generic")
    cells(pil, "reg", 0xaae0000, 0x4000)
    cells(pil, "qcom,pas-id", 9)
    require(pil.string("qcom,firmware-name") == "venus", "Expected Venus firmware")
    memory = check_memory(reserved, linked(pil, "memory-region"))
    vidc = node(VIDC, "qcom,sm8150-vidc")
    base, size = cells(vidc, "reg", 0xaa00000, 0x200000)
    _, spi, _ = cells(vidc, "interrupts", 0, 174, 4)
    context = node(VIDC + "/non_secure_cb", "qcom,msm-vidc,context-bank")
    smmu = check_iommu(tree, providers, context)

    # Phandle numbers differ between stock and OpenDuet. Compare resolved
    # providers and their clock/reset IDs, never the number of a phandle.
    gcc = node("/soc/qcom,gcc", "qcom,gcc-sm8150-v2")
    video = node("/soc/qcom,videocc@ab00000", "qcom,videocc-sm8150-v2")
    cells(video, "reg", 0xab00000, 0x10000)
    for controller in (gcc, video):
        cells(controller, "#clock-cells", 1)
        cells(controller, "#reset-cells", 1)
    g, v = gcc.cell("phandle"), video.cell("phandle")
    cells(video, "clocks", g, 192)
    cells(pil, "clocks", v, 5, v, 4, v, 0)
    cells(vidc, "clocks", g, 195, g, 193, g, 194, v, 4, v, 2, v, 3)
    cells(vidc, "resets", g, 29, v, 0, g, 30, g, 31)
    pil_clocks = names(pil, "clock-names", "xo core ahb")
    clocks = names(vidc, "clock-names", "gcc_video_axic gcc_video_axi0 gcc_video_axi1 core_clk vcodec_clk cvp_clk")
    resets = names(vidc, "reset-names", "video_axi_reset video_core_reset video_axi0_reset video_axi1_reset")
    rates = cells(vidc, "qcom,allowed-clock-rates", 240000000, 338000000, 365000000, 444000000, 533000000)
    rail = linked(video, "vdd_mm-supply")
    require(rail.string("regulator-name") == "pm8150l_s5_level", "Unexpected VIDEO_CC rail")
    domains = {}
    for name, expected, addr in (("iris-ctl", "mvsc_gdsc", 0xab00814), ("vcodec", "mvs0_gdsc", 0xab00874),
                                 ("cvp", "mvs1_gdsc", 0xab008b4)):
        supply = linked(vidc, name + "-supply")
        cells(supply, "reg", addr, 4)
        cells(supply, "clocks", g, 192)
        require(supply.string("regulator-name") == expected and linked(supply, "parent-supply") is rail,
                f"Unexpected {name} power supply")
        domains[name] = expected
    require(linked(pil, "vdd-supply") is linked(vidc, "iris-ctl-supply"), "Unexpected PIL supply")
    llcc = node("/soc/qcom,llcc@9200000/qcom,sm8150-llcc", "qcom,sm8150-llcc")
    cells(llcc, "#cache-cells", 1)
    cells(vidc, "cache-slices", llcc.cell("phandle"), 2, llcc.cell("phandle"), 3)
    buses = {}
    for bus in vidc.children:
        if bus.enabled() and "qcom,msm-vidc,bus" in bus.compatible():
            buses[bus.string("label")] = [bus.cell("qcom,bus-master"), bus.cell("qcom,bus-slave")]
    require(buses == {"cnoc": [1, 596], "venus-arm9-ddr": [63, 512], "venus-ddr": [129, 512],
                      "venus-llcc": [63, 770]}, "Unexpected VIDC bus routes")
    return {"firmware": {"name": "venus", "pas_id": pil.cell("qcom,pas-id"), "reserved": memory},
            "vidc": {"base": hex(base), "size": hex(size), "spi_level_high": spi},
            "smmu": smmu, "domains": domains, "buses": buses, "clock_rates_hz": rates,
            "clocks": clocks, "resets": resets, "pil_clocks": pil_clocks}


def check_probe(text, resources, require_uc=False):
    """Read exactly one venus_survey() from a saved kernel.log.

    Report duplicate or out-of-order records. Keep negative results available
    in JSON even when only part of the survey was recorded.
    """
    errors = []
    fields = {}
    sections = (
        ("", "probe pil bytes xnu_range_pages enabled"),
        ("", "PAS query_rc available support_rc supported"),
        ("", "sid mask matches unused slots"),
        ("MDT ", "staging loaded_bytes private_ram"),
        ("session ", "private_queue waits_for_peer hardware"),
        ("uc ", "queue_pages private_table installed"),
        ("HFI ", "offline_selftest dma pas_start hw_encoded"),
    )
    previous = -1
    for line in text.splitlines():
        if line.startswith(("venus-session:", "venus-uc:")):
            name, _, data = line.partition(":")
            line = "venus: " + name[6:] + data
        elif not line.startswith("venus:"):
            continue
        if line == "venus: no staging RAM":
            errors.append("No private staging RAM")
            continue
        for index, (prefix, keys) in enumerate(sections):
            pattern = "venus: " + prefix + " ".join(
                key + r"=(0x[0-9a-fA-F]{1,16}|-?[0-9]{1,20})" for key in keys.split())
            match = re.fullmatch(pattern, line)
            if match:
                if index <= previous:
                    errors.append("Repeated or out-of-order probe records")
                    break
                previous = index
                for key, raw in zip(keys.split(), match.groups()):
                    fields[key] = int(raw, 16 if raw.startswith("0x") else 10)
                break
        else:
            errors.append("Malformed or unknown Venus record")
    firmware = resources["firmware"]
    memory = firmware["reserved"]
    smmu = resources["smmu"]
    expected = {
        "probe": 1, "pil": int(memory["start"], 16), "bytes": int(memory["size"], 16),
        "xnu_range_pages": 0, "enabled": 0, "PAS": firmware["pas_id"], "query_rc": 0,
        "available": 1, "support_rc": 0, "supported": 1, "sid": int(smmu["stream_id"], 16),
        "mask": int(smmu["stream_mask"], 16), "matches": 0,
        # Sum of the three stock Venus PT_LOAD file sizes, as in venus_stage_image().
        "staging": 1, "loaded_bytes": 1099864, "private_ram": 1, "offline_selftest": 0,
        "private_queue": 1, "waits_for_peer": 1, "hardware": 0,
        "queue_pages": 768, "private_table": 1, "installed": 0,
        "dma": 0, "pas_start": 0, "hw_encoded": 0,
    }
    for _, keys in sections:
        first = keys.split()[0]
        if first == "queue_pages" and not require_uc:
            continue
        if first not in fields:
            errors.append(f"Missing {first} record")
    for key, value in expected.items():
        if key in fields and fields[key] != value:
            errors.append(f"{key}={fields[key]} expected {value}")
    if "slots" in fields and not 0 < fields["unused"] <= fields["slots"] <= 0xff:
        errors.append("No available SMMU match slot or invalid slot count")
    return {"survey_passed": not errors, "observed": fields, "errors": errors,
            "pas_authentication_tested": False, "uc_observed": "queue_pages" in fields,
            "hardware_encoding_verified": False, "device_memory_write_authorized": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path, help="Also compare a merged cepheus-v2.dtb from a640-stock.py")
    parser.add_argument("--probe-log", type=Path, help="Check one saved venus_probe=1 kernel.log")
    parser.add_argument("--require-uc", action="store_true", help="Require a detached queue table test")
    args = parser.parse_args()
    if args.require_uc and not args.probe_log:
        parser.error("--require-uc needs --probe-log")
    try:
        blob = loader_dtb()
        result = inspect(parse_dtb(blob))
        if args.stock:
            stock = args.stock.read_bytes()
            require(inspect(parse_dtb(stock)) == result, "The VIDC resources differ from the stock DTB")
            result["stock_dtb_sha256"] = sha256(stock).hexdigest()
        result["loader_dtb_sha256"] = sha256(blob).hexdigest()
        result["scope"] = "offline DTB validation only"
        if args.probe_log:
            result["scope"] = "Offline DTB and saved survey. No hardware encoding proof or device write permission."
            result["probe"] = check_probe(args.probe_log.read_text(errors="replace"), result, args.require_uc)
        print(json.dumps(result, indent=2))
        if args.probe_log and not result["probe"]["survey_passed"]:
            raise SystemExit(1)
    except (OSError, KeyError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
