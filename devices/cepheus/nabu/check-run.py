#!/usr/bin/env python3
"""Summarize an existing capture after a640/result.py verified its boot inputs."""
from pathlib import Path
import argparse
import hashlib
import json
import re
import statistics
import runpy

here = Path(__file__).resolve().parent


def summarize(run, kit, capture):
    api = runpy.run_path(str(here.parent / "a640/result.py"))
    report = api["summarize"](run, kit, capture, timed_read_only=True)
    words = report["bootargs"].split()
    if not all(token in words for token in ("ufs_write=0", "gpu_lease_renew=1", "bt=-1",
                                            "wcn3990_probe=1", "a640_queue=1")):
        raise ValueError("Unexpected launch profile")
    log = (run / report["capture"] / "kernel.log").read_text(errors="replace")
    matches = re.findall(r"^tl: a640 q (\d+) doorbell_to_start_us (\d+)", log, re.M)
    queue = [int(value) for _, value in matches]
    samples = re.findall(r"^tl: a640 cp window_us=(\d+) busy_pct=(\d+) peak_us=(\d+) current_khz=(\d+) hint_khz=(\d+)", log, re.M)
    diag = report["diagnostic"]
    power = report.get("gpu_power", {})
    fence = report.get("fence") or {}
    metal = bool(report["evidence_verified"] and diag["verdict"] == "ca_compositor_verified"
                 and report.get("readback") == "0x600dc0de" and fence.get("expected")
                 and fence["expected"] == fence.get("observed"))
    # native-owner.h only starts the renewal worker on untimed sessions.
    continuous = "loader_return_after=0" in words
    renewed = bool(power.get("renewals", 0) > 0 and power.get("failed_renewals") == 0)
    return {
        "capture": report["capture"], "time": report["captured_utc"],
        "kernel_sha256": hashlib.sha256((kit / "kernel.macho").read_bytes()).hexdigest(),
        "verified_inputs": report["evidence_verified"], "metal_verified": metal,
        "lease_renewal_expected": continuous, "lease_renewal_verified": renewed if continuous else None,
        "verdict": diag["verdict"], "readback": report["readback"], "fence": fence,
        "power": power, "linked_swaps": len(diag.get("gpu_linked_swaps", [])),
        "queue_samples": len(queue), "median_doorbell_to_start_us": statistics.median(queue) if queue else None,
        "cp_windows": len(samples), "profile_khz": sorted({int(sample[3]) for sample in samples}),
        "extra_hwcg_programmed": "A640 nabu HWCG and CP protection programmed" in log,
        "rtc": re.findall(r"^rtc: .*", log, re.M)[:4],
        "bt_inspection": re.findall(r"^bt-uart: .*", log, re.M)[:24],
        "wcn3990_smem": re.findall(r"^wcn3990: .*", log, re.M)[:4],
        "speaker_route_ready": report.get("audio", {}).get("speaker_route_ready"),
        "amplifier_fault": report.get("audio", {}).get("amplifier_fault"),
    }


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("run", type=Path)
    p.add_argument("--kit", required=True, type=Path)
    p.add_argument("--capture", default="live")
    args = p.parse_args()
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_-]*", args.capture):
        p.error("Expected a capture directory name")
    result = summarize(args.run.resolve(), args.kit.resolve(), args.capture)
    print(json.dumps(result, indent=2))

