#!/usr/bin/env python3
"""Verify a read-only Mi 9 DCVS capture, including actual GCC measurements."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
helpers = runpy.run_path(str(HERE / "pack-dcvs.py"))
require = helpers["require"]
VOTE = re.compile(r"^nabu-dcvs: (boot|load) seq=(\d+) row=(\d+) ack=(0x[0-9a-f]+) "
                  r"echo=(0x[0-9a-f]+) verdict=(\d+) measured_hz=(\d+) hot=(-?\d+)/(-?\d+)$", re.M)


POLICY = re.compile(r"^nabu-dcvs: policy window_us=(\d+) busy_ticks=(\d+) peak_ticks=(\d+) "
                    r"from=(\d+) to=(\d+)$", re.M)
COMPLETE = "nabu-dcvs: complete at 257 MHz"


RATES = (0, 257000000, 345000000, 427000000, 499200000, 585000000)


ACTIVITY = re.compile(r"^nabu-input: seq=(\d+) event_us=(\d+) poll_us=(\d+) measured_us=(\d+) row=(\d+)$", re.M)


def validate_policy(log, votes, boot_count=2, pairs=6, boost=False):
    # Reject lost or interleaved records. A completion marker alone cannot prove a cycle.
    events = [line for line in log.splitlines() if line.startswith("nabu-dcvs: ")]
    require(events and events[0].startswith("nabu-dcvs: baseline "), "Missing baseline")
    records = iter(events[1:])
    activity = ACTIVITY.findall(log)
    require(len(activity) == (len(votes) - boot_count if boost else 0), "Unmatched input clock reading")
    for seq, v in enumerate(votes, start=7):
        require(v["sequence"] == seq, "Gap in HFI sequence")
        if seq > 6 + boot_count:
            match = POLICY.fullmatch(next(records, ""))
            require(match, "Missing policy decision")
            us, busy, peak, prev, target = map(int, match.groups())
            require((prev, target) == (3 - v["row"], v["row"]), "Wrong policy direction")
            if boost:
                actual, event, poll, measured, row = map(int, activity[seq - 7 - boot_count])
                require(actual == seq and target == row and 0 <= event <= poll <= measured and (event or row == 1),
                        "Inconsistent input clock sequence or timestamps")
                require(row != 2 or poll - event < 250000, "Stale touch event")
                v["activity"] = dict(event_us=event, poll_us=poll, measured_us=measured)
            elif target == 2:
                require(0 < us <= 1000000 and 0 < peak <= busy <= 19200000 and
                        (peak > 86400 or (us >= 16000 and busy * 125 > us * 1440)),
                        "Unexplained promotion")
            v["policy"] = dict(window_us=us, busy_ticks=busy, peak_ticks=peak)
        require(VOTE.fullmatch(next(records, "")), "Unexpected DCVS message")
    complete = len(votes) == boot_count + 2 * pairs
    require(list(records) == ([COMPLETE] if complete else []), "Inconsistent DCVS completion")
    return complete


def check(run, kit, capture, require_complete=False, require_touch=False):
    manifest = json.loads((kit / "manifest.json").read_bytes())
    require(manifest["files"]["cepheus-ufs-loader.img"]["sha256"] == helpers["LOADER_HASH"]
            and manifest.get("storage_write") is None and not manifest.get("continuous_session"),
            "Unexpected loader or storage policy")
    api = runpy.run_path(str(HERE.parents[1] / "a640/result.py"))
    proof = api["summarize"](run, kit, capture, timed_read_only=True)
    require(proof["evidence_verified"] and proof["ufs"]["root_mount_verified"] and
            not proof["ufs"]["write_window"] and not proof["ufs"]["watcher_registered"], "UFS proof failed")
    words = proof["kernel_cmdline"].split()
    require(not any(w.startswith("a640_bw=") for w in words), "Use check-bw.py for bandwidth diagnostics")
    touch = "a640_dcvs=2" in words
    sweep = "a640_sweep=5" in words
    boost = "a640_touch_boost=1" in words
    require(not boost or (touch and not sweep), "Unexpected boost profile")
    boot_rows = [2, 3, 4, 5, 4, 3, 2, 1] if sweep else [2, 1]
    pairs = 32 if touch else 6
    require(all(w == "a640_sweep=5" for w in words if w.startswith("a640_sweep=")), "Invalid ceiling")
    wanted = {f"a640_dcvs={1 + int(touch)}", "ufs_write=0", "gpu=0", "metal=1", "adreno_native=7",
              f"touchscreen={int(touch)}", "cpufreq=0", "ddr=0", "haptic=0", "autounlock=0",
              "buttons=0", "thermal=1", "gpu_lease_secs=300", "loader_return_after=265"}
    if touch:
        wanted.update(helpers["TOUCH"])
    keys = [w.partition("=")[0] for w in words]
    require(len(keys) == len(set(keys)) and wanted.issubset(words) and
            not {"a640_gx", "a640_nabu", "gpu_lease_renew", "osm_ui", "th_period_ms"}.intersection(keys),
            "Unexpected DCVS command line")
    raw = (run / capture / "kernel.log").read_bytes()
    log = raw.decode()
    start = re.search(r"^thermal: GX diagnostic preflight ok=1 hottest (\d+) sensor \d+ silent 0", log, re.M)
    require(start and int(start[1]) < 620, "Missing thermal preflight")
    require("ufs-and-owner-verified=1" in log and "gpu-verified=1" in log, "RX2 verification missing")
    require("nabu-dcvs: aborted" not in log and "nabu-dcvs: HFI rejected" not in log and
            "thermal: GX diagnostic stop" not in log and "panic(cpu" not in log, "DCVS stop or failure")
    base = re.search(r"^nabu-dcvs: baseline row=1 measured_hz=(\d+) hot=(\d+)$", log, re.M)
    require(base and 247000000 <= int(base[1]) <= 267000000 and int(base[2]) < 620, "No measured baseline")
    if sweep:
        require("nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4" in log,
                "Missing stock ARC/PERF validation")
    expected = boot_rows + [2, 1] * pairs
    votes = []
    for phase, seq, row, ack, echo, verdict, hz, before, after in VOTE.findall(log):
        seq, row, hz = int(seq), int(row), int(hz)
        require(7 <= seq < 7 + len(expected) and row == expected[seq - 7] and
                phase == ("boot" if seq < 7 + len(boot_rows) else "load"), "Unexpected PERF row or HFI sequence")
        require(int(ack, 0) & 0xfffff == 0x1031e and int(echo, 0) == seq << 20 | 0x41e
                and int(verdict) == 0, "Invalid HFI response")
        require(0 <= int(before) < (620 if row == 2 else 700) and 0 <= int(after) < 700, "Bad TSENS value")
        if row > 2 and row > expected[seq - 8]:
            require(int(before) < 500, "Too warm to raise beyond 345 MHz")
        target = RATES[row]
        require(abs(hz - target) <= 10000000, "GCC clock outside measured tolerance")
        votes.append(dict(phase=phase, sequence=seq, row=row, hz=hz, before_tenths=int(before),
                          after_tenths=int(after), ack=ack, echo=echo))
    require([v["row"] for v in votes[:len(boot_rows)]] == boot_rows, "Incomplete boot sweep")
    complete = validate_policy(log, votes, len(boot_rows), pairs, boost)
    details = {}
    if touch:
        ft = runpy.run_path(str(HERE / "check-touch.py"))["summarize"](log)
        require(not ft["rwtouch"] and "adreno-native: runtime adopted touchscreen=1 RPMh handoff serialized" in log,
                "Touch injection or unverified handoff")
        details["ftm5"] = ft
        if boost:
            spans = []
            runtime = votes[len(boot_rows):]
            for hi, lo in zip(runtime[::2], runtime[1::2]):
                for track in ft["fifo_accepted_tracks"]:
                    down, up = track["down"]["posted_us"], track["up"]["posted_us"]
                    activity = hi["activity"]
                    # The physical event is stamped just before input.c takes its queue mutex.
                    if down - 2000 <= activity["event_us"] <= up and activity["poll_us"] <= up:
                        spans.append(dict(sequence=hi["sequence"], down_us=down, up_us=up,
                            measured_us=activity["measured_us"], during=down <= activity["measured_us"] <= up,
                            returned_us=lo["activity"]["measured_us"]))
            details["touch_cycles"] = spans
    if require_touch:
        require(touch and ft["ready"] and ft["boost"] and not ft["errors"] and ft["rc_seen"] and
                ft["fifo"]["pointer_packets"] and ft["fifo_accepted_tracks"] and ft["input_linked"],
                "No complete, accepted physical touch sequence")
        if boost:
            require(any(s["during"] for s in spans), "No 345 MHz measurement within an accepted physical gesture")
        require(len(votes) >= len(boot_rows) + 2 and proof["diagnostic"]["verdict"] == "ca_compositor_verified"
                and proof["diagnostic"]["gpu_linked_swaps"], "Missing runtime DCVS or composition")
    if require_complete:
        require(complete, "Capture does not contain all configured load cycles")
        require(proof["diagnostic"]["verdict"] == "ca_compositor_verified" and
                proof["diagnostic"]["gpu_linked_swaps"], "Missing GPU-backed composition")
        post = re.findall(r"^tl: h at .+ gpu (\d+)$", log.partition(COMPLETE)[2], re.M)
        require(post and set(post) == {"257"}, "Missing or inconsistent final GPU state")
    samples = [int(x) for x in re.findall(r"^tl: h at \d+ hottest (-?\d+) sensor ", log, re.M)]
    require(samples and 0 <= min(samples) and max(samples) < 700, "Invalid thermal stream")
    fence = proof["fence"] or {}
    require(fence.get("expected") and fence["observed"] == fence["expected"] and
            proof["readback"] == "0x600dc0de" and not proof["diagnostic"]["faulted_submissions"], "CP evidence failed")
    return dict(capture=capture, kernel_sha256=manifest["files"]["kernel.macho"]["sha256"],
                capture_sha256=sha256(raw).hexdigest(), baseline_hz=int(base[1]),
                preflight_tenths=int(start[1]), thermal_samples=len(samples), hottest_tenths=max(
                    [int(start[1]), int(base[2]), *samples] +
                    [v[key] for v in votes for key in ("before_tenths", "after_tenths")]),
                transitions=votes, live_pairs=sum(1 for x, y in zip(votes, votes[1:])
                    if x["phase"] == "load" and x["row"] == 2 and y["sequence"] == x["sequence"] + 1),
                **({"cycle_limit": pairs, "all_pairs_completed": complete, **details} if touch else
                   {"six_pairs_completed": complete}),
                fence=fence, readback=proof["readback"], verdict=proof["diagnostic"]["verdict"],
                linked_swaps=len(proof["diagnostic"]["gpu_linked_swaps"]),
                metal_refusals=len(proof["diagnostic"]["refused"]), ufs_write=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--kit", type=Path, default=helpers["DEFAULT"])
    parser.add_argument("--capture", default="live")
    parser.add_argument("--require-complete", action="store_true",
                        help="also require all configured load cycles, composition and a final 257 MHz reading")
    parser.add_argument("--require-touch", action="store_true",
                        help="also require physical FTM5, accepted input, a runtime cycle and composition")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-zA-Z0-9_-]+", args.capture):
        parser.error("Expected a single capture name")
    print(json.dumps(check(args.run.resolve(), args.kit.resolve(), args.capture, args.require_complete, args.require_touch), indent=2))

