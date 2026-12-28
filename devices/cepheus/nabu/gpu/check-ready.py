#!/usr/bin/env python3
"""Check the DCVS=7 on-screen signal independently of the gesture verdict."""
import argparse
import json
from pathlib import Path
import re
import runpy

api = runpy.run_path(str(Path(__file__).with_name("check-bench.py")))
require = api["require"]
cue = re.compile(r"^nabu-cue: state=([012]) hot=(\d+) sample=(\d+) at=(\d+) idle=([01])$", re.M)
colors = {0xffffc149: "wait", 0xff44f8a7: "tap", 0xff76cafe: "stop"}


def check(run, names, replay=False):
    raw, _ = api["joined"](run, names)
    log = raw.decode()
    manifest = json.loads((run / "kit-manifest.json").read_text())
    api["check_input_source"](replay, manifest, manifest["bootargs"].split(), log)
    labels = ("wait", "auto" if replay else "tap", "stop")
    ft = api["touch"]["summarize"](log)
    if replay:
        require(not ft["fifo"]["pointer_packets"] and not ft["rwtouch"], "Mixed replay input")
    require(ft["ready"] and not ft["errors"] and ft["fifo"]["ui_limit"] == 512 and
            "ftm5: extended ui limit=512 " in log, "Missing extended FTM5 session")
    states = []
    for state, hot, sample, at, idle in api["rows"](cue, log):
        require(not states or states[-1]["at_us"] < at, "Reordered cue transitions")
        if state == 1:
            require(0 <= hot < 550 and 0 < sample <= at <= sample + 500000,
                    "Stale or hot readiness signal")
        states.append(dict(state=labels[state], tenths=hot if hot < 1000 else None,
                           sample_us=sample, at_us=at, idle=bool(idle)))
    require(states and labels[1] in [s["state"] for s in states], "No readiness signal")
    screens = {}
    for name in names:
        folder = run / name
        meta = json.loads((folder / "capture.json").read_bytes())["artifacts"]
        if "screen.raw" not in meta:
            continue
        frame = api["proofs"]["checked"](folder / "screen.raw", meta["screen.raw"])
        require(len(frame) == 4320 * 2340, "Unexpected Mi 9 screen geometry")
        # Sample the solid part of the badge and its dark backing, off the text.
        def pixel(x, y):
            k = 4320 * y + x * 4
            return int.from_bytes(frame[k:k+4], "little")
        accent = pixel(300, 978)
        if (accent in colors and pixel(298, 968) == pixel(301, 986) == accent
                and pixel(535, 978) == 0xff101924):
            screens[name] = labels[1] if colors[accent] == "tap" else colors[accent]
    if replay:
        require("stop" in screens.values() and states[-1]["state"] == "stop", "No replay stop evidence")
    else:
        require({"wait", "tap"}.issubset(screens.values()), "Missing WAIT or TAP screenshot")
    inputs = []
    for kind, finger, _, _, at in api["rows"](api["touch"]["POST"], log):
        if kind == 1:
            visible = [s for s in states if s["at_us"] <= at]
            inputs.append(dict(at_us=at, finger=finger, last_signal=visible[-1]["state"] if visible else None))
    return dict(transitions=states, screenshots=screens, downs=inputs, fifo_ui=ft["fifo"]["ui"],
                ui_limit=ft["fifo"]["ui_limit"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--captures", nargs="+", required=True)
    cli.add_argument("--replay", action="store_true", help="verify the separate automatic profile")
    opt = cli.parse_args()
    print(json.dumps(check(opt.run, opt.captures, opt.replay), indent=2))

