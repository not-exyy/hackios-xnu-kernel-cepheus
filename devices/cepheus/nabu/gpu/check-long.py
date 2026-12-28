#!/usr/bin/env python3
"""Verify a saved long private driver replay: lock/wake steps and renewal-aligned pairs."""
import argparse
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
reference = runpy.run_path(str(HERE / "check-interactive.py"))
api, src, require = (reference[k] for k in ("api", "src", "require"))
proofs = api["proofs"]
PLAN = runpy.run_path(str(HERE / "build-long-replay.py"))["PLAN"]
BASE, RATE, LEASE, TEMP = (reference[k] for k in ("BASE", "RATE", "LEASE", "TEMP"))
EVENTS = len(src["pair"]())

RENEWAL = re.compile(r"^nabu-lease: renew at=(\d+) done=(\d+)$", re.M)
BUSY = re.compile(r"^nabu-interactive-busy: at=(\d+)$", re.M)
FRAME = re.compile(r"^tl: v (\d+) ready (\d+) shown (\d+) done (\d+) composed (\d+) target (\d+) late (\d+) "
                   r"lead (\d+) te (\d+) write (\d+)$", re.M)
BEGIN = re.compile(r"begin cycle=(\d+) kind=(series|off|lock|align_rise|align_fall) block=(\d+) at=(\d+) "
                   r"sample=(\d+) hot=(-?\d+) cool_since=(\d+)$")
EVENT = re.compile(r"event=(\d+) type=(\d+) at=(\d+) hint=(\d+)$")
END = re.compile(r"end cycle=(\d+) events=(\d+) start=(\d+)$")
SKIP = re.compile(r"skip block=(\d+) kind=(series|off|lock|align) hot=(-?\d+)$")
BLOCK = re.compile(r"block=(\d+) base=(\d+)$")
POWER = re.compile(r"power=([01]) at=(\d+) block=(\d+)$")
ALIGN = re.compile(r"align block=(\d+) kind=(rise|fall) lead=(\d+) expected=(\d+)$")
RENEW = re.compile(r"renew block=(\d+) done=(\d+)$")
DONE = re.compile(r"done blocks=(\d+) pairs=(\d+) at=(\d+)$")
FB_PAUSED = "fb-te: paused with display off"
FB_RESUMED = "fb-te: resuming after display wake"

# The RX2 worker sleeps 30 s after the previous reply and then takes the RPMh lock.
RENEW_PERIOD = 30000000
RENEW_PERIOD_SLACK = 100000
RENEW_SPAN_MAX = 100000
# The aligned renewal wakes at base + 30 s; at most one tick (~17 ms) can hold the lock.
RENEW_ALIGN_MAX = 25000
# The aligned pair starts at expected - lead, within one poll wake of the target.
ALIGN_START_MAX = 25000
# The renewal follows the transition before it within one lock hold, and the next
# transition follows the reply within one tick or one busy retry.
RENEW_ADJACENT_MAX = 20000
RENEW_NEXT_MAX = 100000
LOCK_OFF_US = 1700000
LOCK_DESCENT_MAX = 45000
BUSY_SLACK = 5000
STEP_MIN, STEP_MAX = 35000, 80000
WAIT_MAX = 20000


def clocks(log, cycles):
    baseline = BASE.findall(log)
    require(len(baseline) == 1 and abs(int(baseline[0]) - api["rates"][1]) <= 10000000,
            "Missing measured 257 MHz baseline")
    # A pair replayed with the display dark records no transitions.
    path = api["PATH"] * sum(cycle["kind"] != "off" for cycle in cycles)
    steps = api["dcvs"]["VOTE"].findall(log)
    marks = api["rows"](RATE, log)
    bus = api["rows"](api["VOTE"], log)
    require(len(path) == len(steps) == len(marks) == len(bus) == log.count("nabu-dcvs:") ==
            log.count("nabu-interactive:") - 1 == log.count("nabu-bw: vote"),
            "Unexpected or incomplete GPU transitions")
    order = re.findall(r"^nabu-(interactive: baseline|dcvs: load|bw: vote|interactive: seq=)", log, re.M)
    require(order == ["interactive: baseline"] + ["dcvs: load", "bw: vote", "interactive: seq="] * len(path),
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


def parse_pairs(log, temps):
    """Walk the recorded replay program in order; return cycles and their blocks."""
    events = src["pair"]()
    lines = re.findall(r"^nabu-replay: (.*)$", log, re.M)
    armed = f"armed trace={src['SHA']} long=1 blocks={PLAN['blocks']} series={PLAN['series']}"
    require(len(lines) == log.count("nabu-replay:") and lines and lines[0] == armed,
            "Missing or unexpected replay records")
    pos = 1
    cycles, blocks = [], []

    def peek(pattern):
        return pos < len(lines) and pattern.fullmatch(lines[pos]) is not None

    def take(pattern, what):
        nonlocal pos
        require(pos < len(lines), "Truncated replay log: " + what)
        match = pattern.fullmatch(lines[pos])
        require(match is not None, f"Unexpected replay record at {pos + 1}: {lines[pos][:90]}")
        pos += 1
        return match

    def pair(kind, block):
        match = take(BEGIN, "begin")
        cycle, seen, owner, now, sample, hot, cool = match.groups()
        cycle, owner, now, sample, hot, cool = map(int, (cycle, owner, now, sample, hot, cool))
        require(seen == kind and owner == block and cycle == len(cycles) + 1,
                "Unexpected pair kind, block or cycle")
        require(0 < cool <= sample - 1500000 and sample <= now <= sample + 100000 and 0 <= hot <= 535,
                "Pair began without fresh cool readiness")
        power0 = None
        if kind == "lock":
            match = take(POWER, "lock power off")
            require(match[1] == "0" and int(match[3]) == block, "Lock pair must turn the display off")
            power0 = int(match[2])
        actual, hints = [], []
        for i in range(EVENTS):
            match = take(EVENT, "event")
            index, typ, at, hint = map(int, match.groups())
            require(index == i and typ == events[i][0], "Event order")
            actual.append((*events[i][:4], at))
            hints.append(hint)
        match = take(END, "end")
        ended, count, start = map(int, match.groups())
        require(ended == cycle and count == EVENTS and now <= start <= now + WAIT_MAX,
                "Mismatched pair end or start time")
        drift = [at[-1] - start - event[4] for at, event in zip(actual, events)]
        require(all(-1 <= d <= 20001 for d in drift), "Event timing")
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
        before = [h for t, h, _ in temps if 0 <= tap_down - t <= 1500000]
        after = [h for t, h, _ in temps if 0 <= t - tap_up <= 1500000]
        bracket = before[-1:] + [h for t, h, _ in temps if tap_down < t < tap_up] + after[:1]
        require(before and after and max(bracket) < 560, "Thermally ambiguous tap")
        if kind == "lock":
            index = next(i for i, event in enumerate(events) if event[4] >= LOCK_OFF_US)
            require(0 <= actual[index][-1] - power0 <= 5000 and power0 >= start + LOCK_OFF_US - 1,
                    "Lock power-off is not tied to the replayed swipe")
        cycles.append(dict(cycle=cycle, kind=kind, block=block, begin_at=now, start=start, drift=drift,
                           tap_us=tap, tap_boosts=0, tap_tenths=bracket, swipe_us=swipe,
                           first_hint_us=first, down=down, up=up, hints=hints, power0=power0,
                           coincident=coincident, ready_tenths=hot))
        return cycles[-1]

    def skipped(kind, block):
        match = take(SKIP, "skip")
        require(match[2] == kind and int(match[1]) == block, "Unexpected thermal skip")
        hot = int(match[3])
        # A cool last sample alone cannot establish why the 1.5 s gate stayed shut.
        require(535 < hot < 700, f"Unproven thermal skip in block {block} ({kind}, hot={hot})")
        return hot

    for block in range(1, PLAN["blocks"] + 1):
        match = take(BLOCK, "block")
        owner, base = map(int, match.groups())
        require(owner == block, "Block order")
        info = dict(block=block, base=base, series=[], skipped=[], power0=None, power1=None,
                    lock_cycle=None, off_cycle=None, align=None, align_cycle=None,
                    align_skipped=False, renew_done=None)
        while peek(BEGIN) and " kind=series " in lines[pos]:
            require(len(info["series"]) < PLAN["series"], "Too many series pairs")
            earliest = cycles[-1]["up"] + 3000000 if info["series"] else base + 1500000
            cycle = pair("series", block)
            require(earliest <= cycle["begin_at"] <= base + 18500000 + WAIT_MAX,
                    f"Series pair outside the planned window in block {block}")
            info["series"].append(cycle["cycle"])
        if len(info["series"]) < PLAN["series"]:
            if peek(SKIP) and lines[pos].startswith(f"skip block={block} kind=series "):
                info["skipped"].append(("series", skipped("series", block)))
            else:
                last = cycles[info["series"][-1] - 1] if info["series"] else None
                require(last is not None and last["start"] > base + 13700000,
                        "Series ended early without a thermal skip")
        if block & 1:
            if peek(BEGIN) and " kind=lock " in lines[pos]:
                cycle = pair("lock", block)
                require(base + 22000000 <= cycle["begin_at"] <= base + 23000000 + WAIT_MAX,
                        "Lock pair not at the planned time")
                info["lock_cycle"] = cycle["cycle"]
                match = take(POWER, "power on")
                require(match[1] == "1" and int(match[3]) == block, "Missing display wake")
                info["power1"] = int(match[2])
                require(base + 25000000 <= info["power1"] <= base + 25000000 + WAIT_MAX,
                        "Wake not at the planned time")
            elif peek(SKIP) and lines[pos].startswith(f"skip block={block} kind=lock "):
                info["skipped"].append(("lock", skipped("lock", block)))
            else:
                require(False, "Missing lock/wake step")
        else:
            match = take(POWER, "power off")
            require(match[1] == "0" and int(match[3]) == block, "Missing display sleep")
            info["power0"] = int(match[2])
            require(base + 22000000 <= info["power0"] <= base + 22000000 + WAIT_MAX,
                    "Sleep not at the planned time")
            if peek(BEGIN) and " kind=off " in lines[pos]:
                cycle = pair("off", block)
                require(cycle["begin_at"] >= info["power0"] + 500000 - WAIT_MAX and
                        cycle["begin_at"] <= base + 24000000 + WAIT_MAX, "Dark pair not at the planned time")
                info["off_cycle"] = cycle["cycle"]
            elif peek(SKIP) and lines[pos].startswith(f"skip block={block} kind=off "):
                info["skipped"].append(("off", skipped("off", block)))
            else:
                require(False, "Missing dark pair")
            match = take(POWER, "power on")
            require(match[1] == "1" and int(match[3]) == block, "Missing display wake")
            info["power1"] = int(match[2])
            require(base + 26500000 <= info["power1"] <= base + 26500000 + WAIT_MAX,
                    "Wake not at the planned time")
        fall = (block & 1) != 0
        if peek(ALIGN):
            match = take(ALIGN, "align")
            owner, kind, lead, expected = int(match[1]), match[2], int(match[3]), int(match[4])
            require(owner == block and kind == ("fall" if fall else "rise") and
                    lead == (PLAN["lead_fall"] if fall else PLAN["lead_rise"]) and
                    expected == base + RENEW_PERIOD, "Unexpected renewal alignment plan")
            info["align"] = dict(kind=kind, lead=lead, expected=expected)
            if peek(BEGIN) and f" kind=align_{kind} " in lines[pos]:
                cycle = pair(f"align_{kind}", block)
                require(expected - lead <= cycle["start"] <= expected - lead + ALIGN_START_MAX,
                        "Aligned pair did not start at the planned instant")
                info["align_cycle"] = cycle["cycle"]
            elif peek(SKIP) and lines[pos].startswith(f"skip block={block} kind=align "):
                info["skipped"].append(("align", skipped("align", block)))
                info["align_skipped"] = True
            else:
                require(False, "Missing aligned pair or skip")
        elif peek(SKIP) and lines[pos].startswith(f"skip block={block} kind=align "):
            info["skipped"].append(("align", skipped("align", block)))
            info["align_skipped"] = True
        else:
            require(False, "Missing aligned pair or skip")
        match = take(RENEW, "renew")
        require(int(match[1]) == block, "Renew block order")
        info["renew_done"] = int(match[2])
        blocks.append(info)
    match = take(DONE, "done")
    done_blocks, done_pairs, done_at = map(int, match.groups())
    require(done_blocks == PLAN["blocks"] and done_pairs == len(cycles) and pos == len(lines),
            "Incomplete or extended long replay")
    require(blocks[-1]["renew_done"] <= done_at <= blocks[-1]["renew_done"] + 1000000,
            "Replay end time differs from the last renewal")
    return cycles, blocks, done_at


def assign(cycles, votes):
    bounds = [c["begin_at"] for c in cycles] + [1 << 62]
    groups, at = [], 0
    for i, cycle in enumerate(cycles):
        group = []
        while at < len(votes) and votes[at]["us"] < bounds[i + 1]:
            require(votes[at]["us"] >= cycle["begin_at"], "Transition before its pair")
            group.append(votes[at])
            at += 1
        groups.append(group)
    require(at == len(votes), "Transitions outside the replay pairs")
    return groups


def transitions(cycles, groups):
    for cycle, group in zip(cycles, groups):
        if cycle["kind"] == "off":
            require(not group, "Transitions while the display is off")
            cycle["votes"] = 0
            continue
        require([v["row"] for v in group] == api["PATH"], "Unexpected transition rows for " + cycle["kind"])
        rise, fall = group[:4], group[4:]
        require(all(a["event"] <= b["event"] for a, b in zip(rise, rise[1:]))
                and all(v["event"] in cycle["hints"] and cycle["down"] + cycle["first_hint_us"] <= v["event"] <=
                        v["us"] < cycle["up"] and v["us"] - v["event"] < 250000 and v["thermal"][0] < 580
                        for v in rise) and rise[0]["thermal"][0] < 560,
                "Boost not tied to active, qualified swipe")
        if cycle["kind"] == "lock":
            require(all(not v["event"] and cycle["power0"] < v["us"] <= cycle["up"] + 1000000 for v in fall)
                    and cycle["power0"] < fall[0]["us"] <= cycle["power0"] + LOCK_DESCENT_MAX
                    and rise[-1]["us"] < cycle["power0"] < fall[0]["us"] < cycle["up"] < fall[-1]["us"],
                    "Dark display did not end the boost early")
        else:
            require(all(not v["event"] and cycle["up"] < v["us"] <= cycle["up"] + 1000000 for v in fall),
                    "Missing return to idle after release")
        gaps = [b["us"] - a["us"] for run in (rise, fall) for a, b in zip(run, run[1:])]
        require(all(STEP_MIN <= g <= STEP_MAX for g in gaps), "Irregular transition cadence")
        cycle["votes"] = len(group)
        cycle["measured_hz"] = [v["hz"] for v in group]
        cycle["bw_index"] = [v["index"] for v in group]
        cycle["to_585_us"] = rise[-1]["us"] - cycle["down"]
        cycle["before_release_us"] = cycle["up"] - rise[-1]["us"]
        cycle["restored_us"] = fall[-1]["us"] - cycle["up"]
        cycle["max_late_us"] = max(cycle["drift"])


def renewals_of(log):
    found = RENEWAL.findall(log)
    leases = LEASE.findall(log)
    require(len(found) == log.count("nabu-lease: renew at=") and
            len(leases) == log.count("adreno-native: lease op=") > 3 and len({g for _, g in leases}) == 1
            and [int(op) for op, _ in leases] == [1, 2, 2] + [4] * len(found),
            "Missing or failed RX2 lease renewal")
    renewals = []
    for at, done in ((int(at), int(done)) for at, done in found):
        require(0 <= done - at <= RENEW_SPAN_MAX, "Invalid RX2 renewal reply time")
        gap = at - renewals[-1]["done"] if renewals else None
        if gap is not None:
            require(RENEW_PERIOD <= gap <= RENEW_PERIOD + RENEW_PERIOD_SLACK, "Renewal cadence")
        renewals.append(dict(at=at, done=done, span=done - at, gap=gap))
    return renewals


def blocked(log, renewals):
    busy = [int(v) for v in BUSY.findall(log)]
    require(len(busy) == log.count("nabu-interactive-busy:") and
            all(any(r["at"] - BUSY_SLACK <= t <= r["done"] + BUSY_SLACK for r in renewals) for t in busy),
            "Blocked poll outside an RX2 renewal")
    return busy


def alignment(cycles, groups, blocks, renewals, busy):
    dones = [r["done"] for r in renewals]
    require(blocks[0]["base"] in dones, "First block is not based on an RX2 renewal")
    start = dones.index(blocks[0]["base"])
    require(start >= 1, "First block is based on the startup renewal")
    for k, info in enumerate(blocks):
        j = start + 2 * k
        require(j + 1 < len(renewals) and info["base"] == renewals[j]["done"], "Block base differs from renewal cadence")
        require(info["renew_done"] == renewals[j + 1]["done"], "Aligned renewal is not the next RX2 renewal")
        info["renewal"] = j + 1
        if info["align_cycle"] is None:
            info["aligned"] = None
            continue
        require(info["align"] is not None, "Aligned pair without its plan record")
        group = groups[info["align_cycle"] - 1]
        renewal = renewals[j + 1]
        expected, climb = info["align"]["expected"], info["align"]["kind"] == "rise"
        require(0 <= renewal["at"] - expected <= RENEW_ALIGN_MAX, "Renewal missed the planned instant")
        before = [i for i, v in enumerate(group) if v["us"] < renewal["at"]]
        after = [i for i, v in enumerate(group) if v["us"] > renewal["done"]]
        require(before and after and after[0] == before[-1] + 1, "Renewal not inside the transition sequence")
        bi, ai = before[-1], after[0]
        rows = [v["row"] for v in group]
        require(rows[bi] in ((3, 4) if climb else (4, 3, 2)) and rows[ai] == rows[bi] + (1 if climb else -1),
                "Renewal outside the climb or descent")
        wait = renewal["at"] - group[bi]["us"]
        nxt = group[ai]["us"] - renewal["done"]
        require(0 <= wait <= RENEW_ADJACENT_MAX and 0 < nxt <= RENEW_NEXT_MAX,
                f"Renewal not adjacent in block {info['block']} ({rows[bi]}->{rows[ai]}): "
                f"wait={wait} us, next={nxt} us")
        seen = [t for t in busy if renewal["at"] - BUSY_SLACK <= t <= renewal["done"] + BUSY_SLACK]
        info["aligned"] = dict(renewal_at=renewal["at"], renewal_done=renewal["done"], span=renewal["span"],
                               late_us=renewal["at"] - expected, before_seq=group[bi]["seq"], before_row=rows[bi],
                               after_seq=group[ai]["seq"], after_row=rows[ai], wait_us=wait, next_us=nxt,
                               busy=seen)
    verified = [b["align"]["kind"] for b in blocks if b["aligned"] is not None]
    require(set(verified) == {"rise", "fall"}, "Missing renewal coverage on the rise or descent")
    return dict(first_renewal=start, aligned=len(verified))


def panel_worker(log, blocks):
    markers = []
    for line in log.splitlines():
        if "nabu-replay: power=0 at=" in line:
            markers.append("0")
        elif FB_PAUSED in line:
            markers.append("P")
        elif FB_RESUMED in line:
            markers.append("R")
        elif "nabu-replay: power=1 at=" in line:
            markers.append("1")
    # Odd blocks request power-off inside replay_pair, so a hot lock skip omits
    # both requests. Even blocks always toggle power, even if the pair is skipped.
    skipped = sum(any(kind == "lock" for kind, _ in b["skipped"]) for b in blocks)
    count = sum(b["power0"] is not None or b["lock_cycle"] is not None for b in blocks)
    require(count + skipped == PLAN["blocks"], "Missing display sleep/wake steps")
    require(len(markers) == 4 * count, "Missing or unexpected display pause/resume")
    for k in range(count):
        chunk = markers[4 * k:4 * k + 4]
        require(chunk[0] == "0" and chunk[1] == "P" and sorted(chunk[2:]) == ["1", "R"],
                "Panel timing worker pause/resume order")
    require(log.count(FB_PAUSED) == log.count(FB_RESUMED) == count, "Duplicate panel pause or resume")
    return count


def frames(log, votes):
    rows = [(v["us"], v["row"]) for v in votes]
    out, at = [], 0
    for match in FRAME.finditer(log):
        number, ready, shown, done, composed, target, late, lead, te, write = map(int, match.groups())
        require(ready <= shown <= composed <= done, "Invalid frame record")
        while at < len(rows) and rows[at][0] <= shown:
            at += 1
        row = rows[at - 1][1] if at else 1
        out.append(dict(id=number, ready=ready, shown=shown, done=done, late=late, row=row,
                        done_ready=done - ready, shown_ready=shown - ready))
    summary = {}
    for row in sorted({f["row"] for f in out}):
        part = [f for f in out if f["row"] == row]
        latency = sorted(f["shown_ready"] for f in part)
        summary[str(row)] = dict(frames=len(part), late=sum(f["late"] for f in part),
                                 shown_ready_median_us=latency[len(latency) // 2],
                                 shown_ready_max_us=latency[-1],
                                 done_ready_max_us=max(f["done_ready"] for f in part))
    return dict(total=len(out), by_gpu_row=summary)


def full_capture(run, captures):
    """Newest capture that holds the screen and the complete proof; log-only tails may follow it."""
    for name in reversed(captures):
        if (run / name / "screen.raw").is_file():
            return name
    raise ValueError("No full capture with screen.raw among captures")


def check(run, kit, captures):
    require(captures and all(re.fullmatch(r"[a-zA-Z0-9_-]+", c) for c in captures), "Invalid captures")
    manifest = json.loads((kit / "manifest.json").read_bytes())
    proof = proofs["summarize"](run, kit, full_capture(run, captures))
    kernel = proofs["checked"](kit / "kernel.macho", manifest["files"]["kernel.macho"])
    require(b"nabu-interactive: baseline" in kernel and
            b"nabu-replay: armed trace=" + src["SHA"].encode() + b" long=1 blocks=%u series=%u" in kernel and
            b"nabu-lease: renew at=%llu done=%llu" in kernel and b"nabu-interactive-busy: at=%llu" in kernel and
            b"a640_replay" in kernel, "Kernel differs from expected long replay")
    raw, meta = api["joined"](run, captures)
    log = raw.decode()
    words = proof["kernel_cmdline"].split()
    keys = [w.partition("=")[0] for w in words]
    wanted = ("gpu=0 metal=1 adreno_native=7 a640_queue=1 a640_interactive=1 a640_touch_boost=1 "
              "ufs=2 ufs_native=0 ufs_write=0 root_apfs=ufs_darwin loader_return_after=0 "
              "gpu_lease_secs=300 gpu_lease_renew=1 thermal=2 osm_ui=1 touchscreen=1 touch_lat=1 "
              "ftm5_probe=2 ftm5_boost=1 ftm5_pre_power=1 cpufreq=0 ddr=0 buttons=1 haptic=0").split()
    forbidden = "a640_dcvs a640_bench a640_bw a640_sweep a640_physical a640_soak a640_ui_only a640_nabu a640_gx th_period_ms".split()
    expected_meta = dict(sha256=src["SHA"], mode="driver-only", ui_injection=False,
                         source=src["SOURCE"], contacts=[3, 4], events=80, cycles=PLAN["pairs"],
                         blocks=PLAN["blocks"], series=PLAN["series"], session="long",
                         lock_wake=2 * PLAN["blocks"], renew_align=PLAN["blocks"],
                         lead_rise_us=PLAN["lead_rise"], lead_fall_us=PLAN["lead_fall"])
    require(len(set(keys)) == len(keys) and set(wanted) <= set(words) and not set(forbidden).intersection(keys)
            and "a640_replay=1" in words and manifest.get("input_replay") == expected_meta
            and manifest.get("automatic_ui_input") is False
            and manifest.get("interactive_gpu") is True and manifest.get("continuous_session") is True
            and manifest.get("reference_manifest_sha256") == api["dcvs"]["helpers"]["kit"]["REFERENCE"]
            and manifest["openduet"]["sha256"]["boot_image"] == manifest["files"]["cepheus-ufs-loader.img"]["sha256"]
            and manifest["stage"] == "native-ca" and manifest["openduet"]["storage"] == "read-only"
            and manifest["openduet"]["ram_load_only"] is True and proof["evidence_verified"]
            and proof["ufs"]["root_mount_verified"] and proof["ufs"]["write_window"] is None
            and not proof["ufs"]["watcher_registered"] and "var_store: watching:" not in log
            and "backlight: request power=" not in log,
            "Expected renewable read-only long replay profile")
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
                                            "failed to start lease", "nabu-bw: load failed",
                                            "renewable lease failed", "nabu-interactive: failed",
                                            "nabu-interactive: suppressed", "nabu-replay: late",
                                            "nabu-replay: thread failed", "nabu-interactive: HFI budget")),
            "GPU, compositor or renewal fault")
    renewals = renewals_of(log)
    busy = blocked(log, renewals)
    table = api["bw"]["verify_table"](log)
    temps = api["rows"](TEMP, log)
    require(temps and all(0 <= hot < 700 for _, hot, _ in temps) and
            all(a[0] < b[0] for a, b in zip(temps, temps[1:])), "Invalid thermal stream")
    cycles, blocks, done_at = parse_pairs(log, temps)
    baseline, votes = clocks(log, cycles)
    groups = assign(cycles, votes)
    transitions(cycles, groups)
    layout = alignment(cycles, groups, blocks, renewals, busy)
    wakes = panel_worker(log, blocks)
    frame_report = frames(log, votes)
    for cycle in cycles:
        cycle["tenths"] = [t for v in groups[cycle["cycle"] - 1] for t in v["thermal"]]
    skipped = [dict(block=b["block"], kind=k, hot=h) for b in blocks for k, h in b["skipped"]]
    return dict(replay=True, long_replay=True, live_pair_verified=False, idle_verified=False,
                cycles=cycles, blocks=blocks, trace_sha256=src["SHA"], verified_pairs=len(cycles),
                verified_blocks=sum(b["aligned"] is not None for b in blocks), skipped=skipped,
                kernel_sha256=manifest["files"]["kernel.macho"]["sha256"], captures=meta,
                merged_sha256=api["sha256"](raw).hexdigest(), baseline_hz=baseline,
                renewals=renewals, renewal_layout=layout, blocked_polls=busy, display_cycles=wakes,
                frames=frame_report, votes=votes, bw_table=table, ufs_write=False, faults=0,
                thermal_samples=len(temps), done_at=done_at,
                peak_tenths=max([t[1] for t in temps] + [h for v in votes for h in v["thermal"]]),
                transition_tenths=[min(h for v in votes for h in v["thermal"]),
                                   max(h for v in votes for h in v["thermal"])],
                verdict=diag["verdict"], linked_swaps=len(diag["gpu_linked_swaps"]))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--kit", required=True, type=Path)
    cli.add_argument("--captures", nargs="+", default=["live"])
    opts = cli.parse_args()
    print(json.dumps(check(opts.run, opts.kit, opts.captures), indent=2))
