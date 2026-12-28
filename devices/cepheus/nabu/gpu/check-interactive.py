#!/usr/bin/env python3
"""Verify a saved renewable OpenDuet session, either idle or private driver replay."""
import argparse
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
reference = runpy.run_path(str(HERE / "check-pair-replay.py"))
api, src, require = (reference[k] for k in ("api", "src", "require"))
proofs = api["proofs"]
BASE = re.compile(r"^nabu-interactive: baseline seq=6 row=1 index=3 measured_hz=(\d+)$", re.M)
RATE = re.compile(r"^nabu-interactive: seq=(\d+) row=(\d+) at=(\d+) event=(\d+) fence=(\d+)$", re.M)
LEASE = re.compile(r"^adreno-native: lease op=(\d+) result=0 held=1 cx=6 mx=4 blocked=0 generation=([0-9a-f]+)$", re.M)
TEMP = re.compile(r"^tl: h at (\d+) hottest (-?\d+) sensor \d+ .* gpu (\d+)$", re.M)


def clocks(log, replay):
    baseline = BASE.findall(log)
    require(len(baseline) == 1 and abs(int(baseline[0]) - api["rates"][1]) <= 10000000,
            "Missing measured 257 MHz baseline")
    path = api["PATH"] * (4 if replay else 0)
    steps = api["dcvs"]["VOTE"].findall(log)
    marks = api["rows"](RATE, log)
    bus = api["rows"](api["VOTE"], log)
    require(len(path) == len(steps) == len(marks) == len(bus) == log.count("nabu-dcvs:") ==
            log.count("nabu-interactive:") - 1 == log.count("nabu-bw: vote"),
            "Unexpected or incomplete GPU transitions")
    order = re.findall(r"^nabu-(interactive: baseline|dcvs: load|bw: vote|interactive: seq=)", log, re.M)
    require(order == ["interactive: baseline"] + ["dcvs: load", "bw: vote", "interactive: seq="]*len(path),
            "Reordered HFI, BW or interactive records")
    votes = []
    for number, (row, step, mark, vote) in enumerate(zip(path, steps, marks, bus), 7):
        mode, seq, level, ack, echo, verdict, hz, before, after = step
        serial, point, at, event, fence = mark
        before, after, hz = map(int, (before, after, hz))
        index = api["indices"][row]
        require(mode == "load" and serial == int(seq) == number and row == point == int(level)
                and int(ack, 0) & 0xfffff == 0x1031e and int(echo, 0) == (number << 20 | 0x41e)
                and int(verdict) == 0 and vote == (number, row, index, api["ib"][index])
                and abs(hz - api["rates"][row]) < 1000000 and 0 <= before < 700 and 0 <= after < 700
                and (not votes or (votes[-1]["us"] < at and votes[-1]["fence"] <= fence)),
                f"Inconsistent HFI, BW, GCC or thermal evidence at seq={number}")
        votes.append(dict(seq=number, row=row, us=at, event=event, fence=fence, hz=hz,
                          index=index, thermal=[before, after]))
    return int(baseline[0]), votes


def cycles(log, votes, temps):
    events = src["pair"]()
    lines = re.findall(r"^nabu-replay: (.*)$", log, re.M)
    size = len(events) + 2
    require(len(lines) == log.count("nabu-replay:") == 1 + 4*size
            and lines[0] == "armed trace=" + src["SHA"], "Missing or unexpected replay records")
    reports = []
    for n in range(4):
        chunk = lines[1+n*size:1+(n+1)*size]
        begin = re.fullmatch(r"begin cycle=(\d+) at=(\d+) sample=(\d+) hot=(\d+) cool_since=(\d+)", chunk[0])
        end = re.fullmatch(r"end cycle=(\d+) events=(\d+) start=(\d+)", chunk[-1])
        require(begin and end, "Missing replay boundaries")
        cycle, now, sample, hot, cool = map(int, begin.groups())
        done, count, start = map(int, end.groups())
        require(cycle == done == n+1 and count == len(events) and 0 < cool <= sample - 1500000 and
                sample <= now <= sample + 100000 and now <= start <= now + 20000 and hot <= 535 and
                (not n or (cool >= reports[-1]["up_us"] + 3000000 and votes[n*8-1]["us"] < start)),
                "Invalid cycle, spacing or thermal readiness")
        actual, hints, drift = [], [], []
        for i, (line, event) in enumerate(zip(chunk[1:-1], events)):
            match = re.fullmatch(r"event=(\d+) type=(\d+) at=(\d+) hint=(\d+)", line)
            require(match, "Malformed event")
            index, kind, at, hint = map(int, match.groups())
            delta = at - start - event[4]
            require(index == i and kind == event[0] and -1 <= delta <= 20001, "Event timing or order")
            actual.append((*event[:4], at))
            hints.append(hint)
            drift.append(delta)
        # mach_absolute_time is exported in integer microseconds. Only
        # explicitly indexed adjacent MOVEs can share a timestamp. Preserve
        # every position, require an unchanged hint, and verify the model.
        coincident = [i for i in range(1, count) if actual[i][-1] == actual[i-1][-1]]
        require(all(actual[i-1][0] == actual[i][0] == 2 and
                    0 < events[i][4] - events[i-1][4] <= 20 and
                    hints[i-1] == hints[i] and hints[i] in (0, actual[i][-1])
                    for i in coincident), "Ambiguous hint")
        quiet_moves = {i for i in coincident if hints[i] == 0}
        expected, contacts = src["model"]["expected"](actual, replay_moves=True, indexed_quiet_moves=quiet_moves)
        require(expected == hints and len(contacts) == 2, "Driver and filter model disagree")
        (tap, quiet), (swipe, first) = contacts
        tap_down, tap_up, down, up = (actual[i][-1] for i in (0, 4, 5, -1))
        require(quiet is None and not any(hints[:5]) and 0 < tap <= 150000 and down - tap_up >= 500000
                and first and 45000 <= first < swipe and not hints[-1], "Invalid tap or swipe")
        before = [h for t,h,_ in temps if 0 <= tap_down-t <= 1500000]
        after = [h for t,h,_ in temps if 0 <= t-tap_up <= 1500000]
        bracket = before[-1:] + [h for t,h,_ in temps if tap_down < t < tap_up] + after[:1]
        require(before and after and max(bracket) < 560, "Thermally ambiguous tap")
        group = votes[n*8:n*8+8]
        rise = group[:4]
        require(len(group) == 8 and all(a["event"] <= b["event"] for a,b in zip(rise, rise[1:]))
                and all(v["event"] in hints and down+first <= v["event"] <= v["us"] < up and
                        v["us"]-v["event"] < 250000 and v["thermal"][0] < 580 for v in rise)
                and rise[0]["thermal"][0] < 560, "Boost not tied to active, qualified swipe")
        require(all(not v["event"] and up < v["us"] <= up+1000000 for v in group[4:]),
                "Missing return to idle after release")
        reports.append(dict(cycle=cycle, events=count, tap_us=tap, tap_boosts=0, tap_tenths=bracket,
                            swipe_us=swipe, first_hint_us=first, to_585_us=rise[-1]["us"]-down,
                            up_us=up, before_release_us=up-rise[-1]["us"], restored_us=group[-1]["us"]-up,
                            measured_hz=[v["hz"] for v in group], bw_index=[v["index"] for v in group],
                            ready_tenths=hot, max_late_us=max(drift), coincident_move_indices=coincident))
    return reports


def check(run, kit, captures, replay=False):
    require(captures and all(re.fullmatch(r"[a-zA-Z0-9_-]+", c) for c in captures), "Invalid captures")
    manifest = json.loads((kit / "manifest.json").read_bytes())
    proof = proofs["summarize"](run, kit, captures[-1])
    kernel = proofs["checked"](kit / "kernel.macho", manifest["files"]["kernel.macho"])
    require(b"nabu-interactive: baseline" in kernel and
            (b"nabu-replay:" in kernel) == (b"a640_replay" in kernel) == replay and
            (not replay or b"nabu-replay: armed trace=" + src["SHA"].encode() in kernel),
            "Kernel differs from expected input profile")
    raw, meta = api["joined"](run, captures)
    log = raw.decode()
    words = proof["kernel_cmdline"].split()
    keys = [w.partition("=")[0] for w in words]
    wanted = ("gpu=0 metal=1 adreno_native=7 a640_queue=1 a640_interactive=1 a640_touch_boost=1 "
              "ufs=2 ufs_native=0 ufs_write=0 root_apfs=ufs_darwin loader_return_after=0 "
              "gpu_lease_secs=300 gpu_lease_renew=1 thermal=2 osm_ui=1 touchscreen=1 touch_lat=1 "
              "ftm5_probe=2 ftm5_boost=1 ftm5_pre_power=1 cpufreq=0 ddr=0 buttons=1 haptic=0").split()
    forbidden = "a640_dcvs a640_bench a640_bw a640_sweep a640_physical a640_soak a640_ui_only a640_nabu a640_gx th_period_ms".split()
    require(len(set(keys)) == len(keys) and set(wanted) <= set(words) and not set(forbidden).intersection(keys)
            and manifest.get("automatic_ui_input") is False
            and manifest.get("interactive_gpu") is True and manifest.get("continuous_session") is True
            and manifest.get("reference_manifest_sha256") == api["dcvs"]["helpers"]["kit"]["REFERENCE"]
            and manifest["openduet"]["sha256"]["boot_image"] == manifest["files"]["cepheus-ufs-loader.img"]["sha256"]
            and manifest["stage"] == "native-ca" and manifest["openduet"]["storage"] == "read-only"
            and manifest["openduet"]["ram_load_only"] is True and proof["evidence_verified"]
            and proof["ufs"]["root_mount_verified"] and proof["ufs"]["write_window"] is None
            and not proof["ufs"]["watcher_registered"] and "var_store: watching:" not in log,
            "Expected renewable read-only interactive profile")
    if replay:
        require("a640_replay=1" in words and manifest.get("input_replay") ==
                dict(sha256=src["SHA"], mode="driver-only", ui_injection=False,
                     source=src["SOURCE"], contacts=[3,4], events=80, cycles=4), "Wrong replay profile")
    else:
        api["check_input_source"](False, manifest, words, log)
    ft = api["touch"]["summarize"](log)
    require(ft["cmdlines_seen"] == 1 and ft["ready"] and ft["boost"] and not ft["errors"]
            and not ft["rwtouch"] and not ft["contacts"] and not ft["fifo"]["pointer_packets"]
            and not any(k in log for k in ("tl: p ", "nabu-gate:", "nabu-ui:", "nabu-rate:", "nabu-soak:"))
            and not any(api["touch"]["RWT"].match(s.strip()) for s in log.splitlines()), "Mixed input or FTM5 fault")
    diag = proofs["diagnostic"]("native-ca", log)
    fence = proof["fence"] or {}
    require(fence.get("expected") and fence["expected"] == fence["observed"] and proof["readback"] == "0x600dc0de"
            and diag["verdict"] == "ca_compositor_verified" and diag["gpu_linked_swaps"]
            and not diag["faulted_submissions"] and "ufs-and-owner-verified=1" in log and "gpu-verified=1" in log
            and "runtime adopted touchscreen=1 RPMh handoff serialized" in log
            and "nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4" in log
            and not any(s in log for s in ("panic(cpu", "thermal: GX diagnostic stop", "lease failed",
                                            "failed to start lease", "nabu-bw: load failed")), "GPU or compositor fault")
    leases = LEASE.findall(log)
    require(len(leases) == log.count("adreno-native: lease op=") > 3 and len({g for _,g in leases}) == 1
            and [int(op) for op,_ in leases] == [1,2,2] + [4]*(len(leases)-3)
            and not proof["gpu_power"]["failed_renewals"], "Missing or failed RX2 lease renewal")
    table = api["bw"]["verify_table"](log)
    baseline, votes = clocks(log, replay)
    temps = api["rows"](TEMP, log)
    require(temps and all(0 <= hot < 700 for _,hot,_ in temps) and
            all(a[0] < b[0] for a,b in zip(temps,temps[1:])), "Invalid thermal stream")
    reports = cycles(log, votes, temps) if replay else []
    if not replay:
        require(all(mhz == 257 for _,_,mhz in temps), "Non-idle clock observed")
    return dict(replay=replay, live_pair_verified=False, idle_verified=not replay, cycles=reports,
                trace_sha256=src["SHA"] if replay else None, verified_pairs=len(reports),
                kernel_sha256=manifest["files"]["kernel.macho"]["sha256"], captures=meta,
                merged_sha256=api["sha256"](raw).hexdigest(), baseline_hz=baseline, votes=votes,
                bw_table=table, renewals=len(leases)-3, ufs_write=False, faults=0,
                thermal_samples=len(temps), peak_tenths=max([t[1] for t in temps]+[h for v in votes for h in v["thermal"]]),
                verdict=diag["verdict"], linked_swaps=len(diag["gpu_linked_swaps"]))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    cli.add_argument("--captures", nargs="+", default=["live"])
    cli.add_argument("--replay", action="store_true", help="Require all four private driver cycles")
    opts = cli.parse_args()
    print(json.dumps(check(opts.run, opts.kit, opts.captures, opts.replay), indent=2))
