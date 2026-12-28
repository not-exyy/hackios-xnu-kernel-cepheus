#!/usr/bin/env python3
"""Check an RX2 capture against Mi 9's DTB, HFI replies, clocks and completed CP work."""
import argparse
from collections import deque
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
dcvs = runpy.run_path(str(HERE / "check-dcvs.py"))
table = runpy.run_path(str(HERE / "verify-bw-table.py"))
require = dcvs["require"]
HZ, BW, IB = (table[key] for key in ("HZ", "BW", "IB"))
BOOT = [2, 1, 2, 3, 4, 5, 4, 3, 2, 1]
CA = re.compile(r"nabu-bw: ca seq=(\d+) row=(\d+) start=(\d+) end=(\d+) ticks=(\d+) peak=(\d+) "
                r"elapsed_us=(\d+) rptr=(\d+) wptr=(\d+) final_hz=(\d+) hot=(\d+)")


def verify_table(log):
    bcm = re.findall(r"^nabu-bw: (\w+) addr=(0x\w+) unit=(\d+) width=(\d+) vcd=(\d+)$", log, re.M)
    require([(name, int(addr, 0)) for name, addr, *_ in bcm] ==
            [("SH0", 0x5003c), ("MC0", 0x50000), ("ACV", 0x5000c)], "Missing BCM addresses")
    vcd = [int(x[4]) for x in bcm]
    require(vcd[0] != vcd[2] or vcd[0] == vcd[1], "Discontinuous VCD group")
    commits = [vcd[i] != vcd[i + 1] for i in range(2)] + [True]
    wait = sum(int(last) << i for i, last in enumerate(commits))
    rows = re.findall(r"^nabu-bw: index=(\d+) ib_kbps=(\d+) sh=(0x\w+|0) mc=(0x\w+|0) "
                      r"acv=(0x\w+|0) wait=(0x\w+)$", log, re.M)
    require(len(rows) == len(IB), "Missing DDR levels")
    for i, (index, ib, sh, mc, acv, mask) in enumerate(rows):
        require((int(index), int(ib), int(mask, 0)) == (i, IB[i], wait), "Bad DDR index, IB or wait")
        for j, value in enumerate((sh, mc, acv)):
            word = int(commits[j]) << 30
            if i:
                peak = 8
                if j < 2:
                    unit, width = map(int, bcm[j][2:4])
                    require(unit and 0 < width <= 256, "Invalid BCM scale")
                    peak = max(1, min(16383, IB[i] * width // (16, 4)[j] * 1000 // unit))
                word |= (1 << 29) | peak
            require(int(value, 0) == word, f"Bad BCM word at index {i} for {bcm[j][0]}")
    ack = re.findall(r"^nabu-bw: table levels=12 ack=0x110303 echo=0x20a003 verdict=0 rpmh=(0x\w+)$", log, re.M)
    require(len(ack) == 1 and int(ack[0], 0) & 0xf11 == 0xf11, "Bad BW_TABLE ACK or RPMh enables")
    return dict(levels=len(rows), rpmh=ack[0], wait=wait, bcm=bcm)


def verify_load(log, require_ca):
    bus = verify_table(log)
    require(("adreno: A640 native blit verified=1 compared=1024 wrong=0 first_bad_pixel=0xffffffff "
             "first_bad_value=0 color_fence=0xc0c0c0c cache_fence=0xd0e0d0e marker=0x424c4954 "
             "RPTR=132 WPTR=132") in log.splitlines(), "Missing cold BLIT validation")
    # XNU sometimes loses the newline after a long MiniIOSurface line.
    # Accept a complete CA record at that boundary, never fill in lost fields.
    lines = deque()
    for line in log.splitlines():
        if line.startswith("MiniIOSurface: ") and "nabu-bw: ca " in line:
            line = line[line.index("nabu-bw: ca "):]
        if (line.startswith(("nabu-dcvs:", "nabu-blit:", "nabu-bw:"))
                and not line.startswith(("nabu-bw: SH0 ", "nabu-bw: MC0 ", "nabu-bw: ACV ",
                                         "nabu-bw: index=", "nabu-bw: table "))):
            lines.append(line)

    def match(pattern):
        line = lines.popleft() if lines else ""
        found = re.fullmatch(pattern, line)
        require(found, "Unexpected or missing record " + repr(line))
        return found

    base = match(r"nabu-dcvs: baseline row=1 measured_hz=(\d+) hot=(\d+)")
    require(abs(int(base[1]) - HZ[1]) <= 10000000 and int(base[2]) < 620, "Invalid 257 MHz baseline")
    votes, blits, windows = [], [], []

    def step(row):
        seq = 7 + len(votes)
        phase, actual, level, ack, echo, verdict, hz, before, after = match(dcvs["VOTE"]).groups()
        require((phase, int(actual), int(level)) == ("boot" if seq <= 16 else "load", seq, row),
                f"Unexpected transition at seq={seq}")
        require(int(ack, 0) & 0xfffff == 0x1031e and int(echo, 0) == (seq << 20 | 0x41e)
                and int(verdict) == 0, "Invalid HFI response")
        require(abs(int(hz) - HZ[row]) <= 10000000, "GCC readback outside tolerance")
        prev = votes[-1]["row"] if votes else 1
        limit = 700 if row < prev else 620 if row == 2 else 500 if seq <= 16 else 590
        require(0 <= int(before) < limit and 0 <= int(after) < 700, "Bad TSENS value")
        match(f"nabu-bw: vote seq={seq} row={row} index={BW[row]} ib_kbps={IB[BW[row]]}")
        votes.append(dict(sequence=seq, row=row, phase=phase, hz=int(hz), index=BW[row],
                          ib_kBps=IB[BW[row]], before_tenths=int(before), after_tenths=int(after)))
        return seq

    for row in BOOT:
        seq = step(row)
        if 10 <= seq <= 12:
            ptr = 132 + (row - 2) * 8 * 120
            marker = 0x424c0008 | row << 8
            ticks = int(match(fr"nabu-blit: row={row} batches=8 pixels=8192 wrong=0 ticks=(\d+) "
                              fr"rptr={ptr} wptr={ptr} marker={marker:#x}")[1])
            hz, hot = map(int, match(fr"nabu-bw: blit seq={seq} row={row} final_hz=(\d+) hot=(\d+)").groups())
            require(8 <= ticks <= 8 * 1920000 and abs(hz - HZ[row]) <= 10000000 and hot < 550,
                    "Unverified offscreen fill")
            blits.append(dict(row=row, initial_hz=votes[-1]["hz"], final_hz=hz,
                              ticks=ticks, pixels=8192, wrong=0, hot_tenths=hot))

    attempts, returned, loaded = 0, False, False
    while lines and attempts < 3 and not loaded:
        attempts += 1
        for row in range(2, 6):
            seq = step(row)
            actual, level, start, end, ticks, peak, us, rp, wp, hz, hot = map(int, match(CA).groups())
            count = (end - start) & 0xffffffff
            require((actual, level) == (seq, row) and rp == wp < 8192 and us >= 125000 and
                    abs(hz - HZ[row]) <= 10000000 and hot < 700, "Bad compositor interval")
            active = bool(count and 0 < peak <= ticks <= 19200000)
            if active:
                begin = log.index(f"nabu-bw: vote seq={seq} ")
                stop = log.index(f"nabu-bw: ca seq={seq} ", begin)
                commands = log[begin:stop]
                queued = re.findall(r"^tl: Q (\d+) at \d+: [1-9]\d* buffers, \d+ big, [1-9]\d* words$", commands, re.M)
                times = re.findall(r"^tl: q (\d+) took (\d+) from \d+$", commands, re.M)
                done = re.findall(r"^adreno-native: user fence=(\d+) observed=\1 RPTR=(\d+) WPTR=\2 "
                                  r"fault=0 gpu_fsr=\w+ gmu_fsr=\w+ global=0$", commands, re.M)
                require(len(queued) == len(times) == len(done) == count, "Missing CP records")
                require([x[0] for x in times] == [x[0] for x in done] == queued and
                        [int(f) for f in queued] == [(start+i+1) & 0xffffffff for i in range(count)]
                        and int(done[-1][1]) == rp, "Fence or ring mismatch")
                # tl: q truncates each time independently to whole microseconds.
                durations = [int(x[1]) for x in times]
                require(0 <= ticks * 10 // 192 - sum(durations) < count and
                        max(durations) == peak * 10 // 192, "Inconsistent CP durations")
            windows.append(dict(attempt=attempts, row=row, initial_hz=votes[-1]["hz"], final_hz=hz,
                                start=start, end=end, count=count, ticks=ticks, peak=peak, elapsed_us=us,
                                hot_tenths=hot, active=active))
            if row == 5 or not active or hot >= 580 or us > 1000000:
                loaded = row == 5 and active
                break
        for down in range(row - 1, 0, -1):
            step(down)
        if loaded or attempts == 3:
            match(f"nabu-bw: returned row=1 index=3 attempts={attempts} loaded={int(loaded)}")
            returned = True
    require(not lines, "Unexpected extra records")
    if require_ca:
        require(returned and loaded, "No completed loaded UI sweep")
        post = re.findall(r"^tl: h at .+ gpu (\d+)$", log.partition("nabu-bw: returned")[2], re.M)
        require(post and set(post) == {"257"}, "Missing or inconsistent final GPU state")
    return dict(bus=bus, baseline_hz=int(base[1]), transitions=votes, blits=blits,
                ca_windows=windows, returned=returned, ca_loaded=loaded)


def check(run, kit, capture, require_ca):
    dt = table["verify_dtb"]()
    manifest = json.loads((kit / "manifest.json").read_bytes())
    require(manifest["files"]["cepheus-ufs-loader.img"]["sha256"] == dcvs["helpers"]["LOADER_HASH"]
            and manifest.get("storage_write") is None and manifest.get("continuous_session") is False
            and manifest["return_after_seconds"] == 265 and manifest["lease_seconds"] == 300, "Bad RX2 policy")
    api = runpy.run_path(str(HERE.parents[1] / "a640/result.py"))
    proof = api["summarize"](run, kit, capture, timed_read_only=True)
    require(proof["evidence_verified"] and proof["ufs"]["root_mount_verified"] and
            not proof["ufs"]["write_window"] and not proof["ufs"]["watcher_registered"], "UFS proof failed")
    words = proof["kernel_cmdline"].split()
    keys = [w.partition("=")[0] for w in words]
    wanted = {"a640_bw=1", "a640_dcvs=1", "a640_queue=1", "ufs_write=0", "gpu=0", "metal=1",
              "adreno_native=7", "touchscreen=0", "cpufreq=0", "ddr=0", "haptic=0", "autounlock=0",
              "buttons=0", "thermal=1", "gpu_lease_secs=300", "loader_return_after=265"}
    require(len(keys) == len(set(keys)) and wanted.issubset(words) and
            not {"a640_gx", "a640_sweep", "a640_touch_boost", "a640_nabu", "gpu_lease_renew",
                 "osm_ui", "th_period_ms"}.intersection(keys), "Unexpected BW command line")
    raw = (run / capture / "kernel.log").read_bytes()
    log = raw.decode()
    start = re.search(r"^thermal: GX diagnostic preflight ok=1 hottest (\d+) sensor \d+ silent 0", log, re.M)
    require(start and int(start[1]) < 620, "Missing thermal preflight")
    require("ufs-and-owner-verified=1" in log and "gpu-verified=1" in log and
            "nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4" in log,
            "Missing PERF or RX2 validation")
    require("thermal: GX diagnostic stop" not in log and "panic(cpu" not in log, "Thermal stop or panic")
    samples = [int(x) for x in re.findall(r"^tl: h at \d+ hottest (-?\d+) sensor ", log, re.M)]
    require(samples and 0 <= min(samples) and max(samples) < 700, "Bad thermal stream")
    evidence = verify_load(log, require_ca)
    fence, diagnostic = proof["fence"] or {}, proof["diagnostic"]
    require(fence.get("expected") and fence["observed"] == fence["expected"] and
            proof["readback"] == "0x600dc0de" and not diagnostic["faulted_submissions"], "CP evidence failed")
    tag = fence["expected"]
    final = ("adreno: A640 native submit=3012 complete=3012 RPTR=3012 WPTR=3012 "
             f"fence={tag:#x} expected={tag:#x} marker=0x600dc0de CPfault=0 GMUfsr=0x400 "
             "GPUfsr=0x400 global=0 GXoff=0 reset=0")
    require(not proof["gpu_power"]["failed_renewals"] and not proof["gpu_power"]["renewals"], "Unexpected renewal")
    require(proof["cp_pointers"] == {"rptr": 20, "wptr": 20} and final in log.splitlines(),
            "Invalid initial or final CP ring state")
    for w in evidence["ca_windows"]:
        w["display_fences"] = [s["fence"] for s in diagnostic["gpu_linked_swaps"]
                               if 0 < ((s["fence"] - w["start"]) & 0xffffffff) <= w["count"]]
    if require_ca:
        require(diagnostic["verdict"] == "ca_compositor_verified" and diagnostic["gpu_linked_swaps"],
                "Missing GPU-backed composition")
    return dict(capture=capture, kernel_sha256=manifest["files"]["kernel.macho"]["sha256"],
                capture_sha256=sha256(raw).hexdigest(), dtb_sha256=dt["dtb_sha256"],
                preflight_tenths=int(start[1]), thermal_samples=len(samples), peak_tenths=max(samples),
                fence=fence, readback=proof["readback"], verdict=diagnostic["verdict"],
                linked_swaps=len(diagnostic["gpu_linked_swaps"]), metal_refusals=len(diagnostic["refused"]),
                client_fences=len(proof["client_submissions"]), faulted_submissions=len(diagnostic["faulted_submissions"]),
                ufs_write=False, **evidence)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--kit", type=Path, default=dcvs["helpers"]["INPUT"] / "a640-bw-ro-kit")
    parser.add_argument("--capture", default="live")
    parser.add_argument("--require-ca", action="store_true", help="require loaded compositor sweep and return")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-zA-Z0-9_-]+", args.capture):
        parser.error("Expected a single capture name")
    print(json.dumps(check(args.run.resolve(), args.kit.resolve(), args.capture, args.require_ca), indent=2))

