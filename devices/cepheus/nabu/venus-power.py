#!/usr/bin/env python3
"""Verify SM8150 v2 VideoCC, GDSC, bridge and bus dependencies offline.

Compare the pinned RAM loader with a merged Mi 9 DTB. Optionally check one
saved command DB inventory. No MMIO or vote submission is implemented here.
"""
import argparse
import json
from pathlib import Path
import re
import runpy

platform = runpy.run_path(str(Path(__file__).with_name("venus-platform.py")))
require, cells = platform["require"], platform["cells"]
GCC, VIDEO = "/soc/qcom,gcc", "/soc/qcom,videocc@ab00000"
RAILS = ("cx.lvl", "mx.lvl", "mmcx.lvl")
# DT cell ID, bus width, aggregation ports, BCMs on the route.
CFG = ((1, 32, 2, "SH5"), (10071, 8, 1, "SH2"), (161, 8, 1, "SN15"),
       (10036, 8, 1, "SN3"), (10035, 8, 1, "CN0"), (596, 4, 1, "CN0"))
DDR = ((63, 32, 1, "MM3"), (772, 32, 1, "MM2"), (133, 32, 1, ""),
       (770, 16, 4, "SH0"), (129, 4, 4, ""), (512, 4, 4, "MC0 ACV"))
BCMS = tuple(dict.fromkeys(b for *_, names in CFG + DDR for b in names.split()))
CLOCKS = ("gcc_video_axic", "gcc_video_axi0", "gcc_video_axi1", "core_clk", "vcodec_clk", "cvp_clk")
RESETS = ("video_axi_reset", "video_core_reset", "video_axi0_reset", "video_axi1_reset")
# CBCR offsets are from MiCode gcc-sm8150.c and videocc-sm8150.c.
# The same registers carry reset bit 2 and branch enable bit 0.
BRANCH = (0xb02c, 0xb024, 0xb028, 0x850, 0x890, 0x8d0)
DOMAINS = (("iris-ctl", "mvsc", 0x814), ("vcodec", "mvs0", 0x874), ("cvp", "mvs1", 0x8b4))


def strings(node, prop, *expected):
    require(node.props.get(prop) == b"".join(s.encode() + b"\0" for s in expected),
            f"Unexpected {node.name}/{prop}")


def inspect(tree):
    info = platform["inspect"](tree)
    nodes = {n.cell("phandle"): n for _, n in tree.walk() if "phandle" in n.props}

    def node(path):
        n = tree.find(path)
        require(n and n.enabled(), f"Missing or disabled {path}")
        return n

    def linked(n, prop):
        handle = n.cells(prop)
        target = nodes.get(handle[0]) if len(handle) == 1 else None
        require(target and target.enabled(), f"Invalid {n.name}/{prop}")
        return target

    gcc, video = node(GCC), node(VIDEO)
    vidc, pil = node(platform["VIDC"]), node(platform["PIL"])
    for cc in gcc, video:
        cells(cc, "#clock-cells", 1)
        cells(cc, "#reset-cells", 1)
    gbase, _ = cells(gcc, "reg", 0x100000, 0x1f0000)
    vbase = video.cell("reg")
    strings(video, "clock-names", "cfg_ahb_clk")
    for dev, names in ((vidc, CLOCKS), (pil, ("xo", "core", "ahb"))):
        strings(dev, "clock-names", *names)
        strings(dev, "qcom,proxy-clock-names", *names)
    strings(vidc, "reset-names", *RESETS)
    cells(vidc, "qcom,clock-configs", 0, 0, 0, 1, 1, 1)
    strings(pil, "qcom,proxy-reg-names", "vdd")
    for key in ("qcom,core-freq", "qcom,ahb-freq"):
        cells(pil, key, 200000000)
    cells(pil, "qcom,proxy-timeout-ms", 100)
    cells(pil, "qcom,msm-bus,vectors-KBps", 63, 512, 0, 0, 63, 512, 0, 304000)

    # Resolve the MM rail all the way through its two dependency regulators.
    rail = linked(video, "vdd_mm-supply")
    require(linked(gcc, "vdd_mm-supply") is rail, "GCC VDD_MM mismatch")
    rsc = node("/soc/mailbox@18220000")
    cells(rsc, "qcom,drv-id", 2)
    child = rail
    for resource, suffix, minimum in (("mmcx", "s5_level", 65), ("mx", "s4_mmcx_sup_level", 17),
                                      ("cx", "s6_mmcx_sup_level", 49)):
        provider = node("/soc/rpmh-regulator-" + resource + "lvl")
        require(child in provider.children, f"Unexpected regulator for {resource}")
        strings(provider, "compatible", "qcom,rpmh-arc-regulator")
        strings(provider, "qcom,resource-name", resource + ".lvl")
        cells(provider, "mboxes", rsc.cell("phandle"), 0)
        strings(child, "regulator-name", "pm8150l_" + suffix)
        cells(child, "qcom,set", 3)
        cells(child, "regulator-min-microvolt", minimum)
        if resource != "cx":
            child = linked(provider, child.string("regulator-name") + "-parent-supply")

    # The downstream regulator parser walks properties in DTB order.
    require([p for p in vidc.props if p.endswith("-supply")] == [k + "-supply" for k, _, _ in DOMAINS],
            "Unexpected VIDC supply order")
    for key, name, offset in DOMAINS:
        gdsc = linked(vidc, key + "-supply")
        strings(gdsc, "compatible", "qcom,gdsc")
        strings(gdsc, "regulator-name", name + "_gdsc")
        cells(gdsc, "reg", vbase + offset, 4)
        strings(gdsc, "clock-names", "ahb_clk")
        cells(gdsc, "clocks", gcc.cell("phandle"), 192)
        require(linked(gdsc, "vdd_parent-supply") is rail, f"{key} GDSC parent mismatch")
        require(gdsc.props.get("qcom,support-hw-trigger") == (None if key == "iris-ctl" else b""),
                f"Unexpected {key} HW trigger")
        cells(gdsc, "qcom,msm-bus,vectors-KBps", 1, 596, 0, 0, 1, 596, 0, 1)
    for dev in [pil] + [linked(vidc, key + "-supply") for key, _, _ in DOMAINS]:
        cells(dev, "qcom,msm-bus,num-cases", 2)
        cells(dev, "qcom,msm-bus,num-paths", 1)

    bus = node("/soc/ad-hoc-bus")
    paths = {}
    for key, route in (("bus_cnoc", CFG), ("arm9_bus_ddr", DDR),
                       ("venus_bus_ddr", DDR[-2:]), ("venus_bus_llcc", DDR[:4])):
        client = node(platform["VIDC"] + "/" + key)
        cells(client, "qcom,bus-master", route[0][0])
        cells(client, "qcom,bus-slave", route[-1][0])
        agg = key.startswith("venus_bus")
        strings(client, "qcom,bus-governor", "msm-vidc-" + key.split("_")[-1] if agg else "performance")
        cells(client, "qcom,bus-range-kbps", 1000, 0x63af88 if agg else 1000)
        prev, path = None, []
        for ident, width, ports, bcms in route:
            found = [n for n in bus.children if n.cell("cell-id") == ident]
            require(len(found) == 1 and found[0].enabled(), f"Missing or duplicate interconnect node {ident}")
            n = found[0]
            if prev:
                require(n.cell("phandle") in prev.cells("qcom,connections"), f"Broken link to {n.name}")
            cells(n, "qcom,buswidth", width)
            cells(n, "qcom,agg-ports", ports)
            voters = [nodes.get(h) for h in n.cells("qcom,bcms")]
            require(len(voters) == len(bcms.split()), f"BCM count mismatch for {n.name}")
            for bcm, expected in zip(voters, bcms.split()):
                require(bcm in bus.children and bcm.enabled() and "qcom,bcm-dev" in bcm.props,
                        f"Invalid BCM on {n.name}")
                strings(bcm, "qcom,bcm-name", expected)
                strings(linked(bcm, "qcom,rscs"), "label", "apps_rsc")
            if ident == 596:
                require(linked(n, "mmcx-supply") is rail, "VENUS_CFG supply mismatch")
            path.append(n.name)
            prev = n
        paths[key] = path

    branches = [hex((gbase if i < 3 else vbase) + offset) for i, offset in enumerate(BRANCH)]
    return dict(vpu=5, domains=[hex(vbase + off) for _, _, off in DOMAINS],
                clock_cbcr=dict(zip(CLOCKS, branches)), rates_hz=info["clock_rates_hz"],
                reset_cbcr=dict(zip(RESETS, [branches[i] for i in (0, 3, 1, 2)])),
                reset_bit=2, assert_all_then_wait_us=[150, 250], paths=paths, bcms=BCMS)


def inventory(log):
    lines = [line for line in log.splitlines() if line.startswith("venus-power:")]
    require(lines, "Missing Venus power inventory")
    summary = re.fullmatch(r"venus-power: cmd_db_bytes=(\d+) invalid_mask=(0x[0-9a-f]+|0) mmio=0 votes=0 resets=0",
                           lines[-1])
    require(summary, "Missing or malformed command DB result")
    bad = int(summary[2], 0)
    names = RAILS + BCMS
    require(bad < 1 << len(names), "Unknown error bits")
    result = {}
    for line in lines[:-1]:
        m = re.fullmatch(r"venus-power: (arc|bcm)=([^ ]+) addr=(0x[0-9a-f]+) (.*)", line)
        require(m and m[2] in names and m[2] not in result, "Invalid or duplicate resource")
        name, addr = m[2], int(m[3], 16)
        arc = name in RAILS
        require((m[1] == "arc") == arc and addr >> 16 == (3 if arc else 5) and
                addr % (16 if arc else 4) == 0, f"Invalid {name} resource address")
        if arc:
            meta = re.fullmatch(r"levels=(\d+) ge64_index=(\d+)", m[4])
            require(meta and 0 < int(meta[2]) < int(meta[1]) <= 16, f"Invalid ARC metadata for {name}")
        else:
            meta = re.fullmatch(r"unit=(\d+) width=(\d+) vcd=(\d+)", m[4])
            require(meta and int(meta[3]) < 256 and int(meta[1]) < 2**32 and int(meta[2]) < 65536
                    and (name == "ACV" or int(meta[1]) * int(meta[2])), f"Invalid BCM metadata for {name}")
        result[name] = addr
    invalid = [name for i, name in enumerate(names) if bad & (1 << i)]
    require(list(result) == [name for name in names if name in result] and
            set(names) <= set(result) | set(invalid), "Missing or out-of-order resource records")
    if not bad:
        require(int(summary[1]) >= 144 + 24 * len(names) and len(set(result.values())) == len(names),
                "Inconsistent database size or duplicate addresses")
    return dict(metadata_valid=not bad, invalid=invalid, addresses={k: hex(v) for k, v in result.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path)
    parser.add_argument("--probe-log", type=Path)
    args = parser.parse_args()
    try:
        report = inspect(platform["parse_dtb"](platform["loader_dtb"]()))
        if args.stock:
            require(report == inspect(platform["parse_dtb"](args.stock.read_bytes())), "DTB mismatch")
            report["stock_matches"] = True
        report.update(scope="Resource metadata only", power_on_verified=False, writes_authorized=False)
        if args.probe_log:
            report["command_db"] = inventory(args.probe_log.read_text(errors="replace"))
        print(json.dumps(report, indent=2))
        if args.probe_log and not report["command_db"]["metadata_valid"]:
            raise SystemExit(1)
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
