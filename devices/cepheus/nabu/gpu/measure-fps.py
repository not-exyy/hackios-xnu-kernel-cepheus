#!/usr/bin/env python3
"""Measure completed UI swaps in the Mi 9 22-gesture RAM diagnostic.

Main FPS counts writes from software DOWN to 500 ms after UP, including idle
gaps. It is not a count of distinct pixels or proof of panel scanout. The
frequency labels are the planned schedule. Check GX and TSENS independently.
"""
import argparse
import json
import math
from pathlib import Path
import re
from statistics import median

LOW = (5, 6, 7, 20, 21, 22)
ALL_LOW = (5, 6, 7, 8, 19, 20, 21, 22)
HIGH = (11, 12, 13, 14, 15, 16)
FRAME = re.compile(r"tl: v (\d+) ready (\d+) shown (\d+) done (\d+) composed (\d+) "
                   r"target (\d+) late (\d+) lead (\d+) te (\d+) write (\d+)\b")
POST = re.compile(r"tl: p ([123]) (\d+) (\d+) (\d+) at (\d+)")
ACK = re.compile(r"tl: i ([123]) posted (\d+) read (\d+) sent (\d+)[^\n]*? accepted ([01])")
MARK = re.compile(r"nabu-ui: down=(\d+) at=(\d+)")
PHYSICAL = re.compile(r"nabu-ui: physical=(\d+) at=(\d+)")


def numbers(regex, log):
    return sorted(set(tuple(map(int, row)) for row in re.findall(regex, log)))


def stats(samples):
    if not samples:
        return None
    samples = sorted(samples)
    return dict(median_ms=median(samples) / 1000, p95_ms=samples[math.ceil(.95 * len(samples)) - 1] / 1000,
                max_ms=samples[-1] / 1000, over_40ms=sum(x > 40000 for x in samples))


def aggregate(windows, ids):
    if not ids or not all(i in windows for i in ids):
        return None
    rows = [windows[i] for i in ids]
    duration = sum(w["window_us"] for w in rows)
    count = sum(w["frames"] for w in rows)
    gaps = [dt for w in rows for dt in w["gaps_us"]]
    active_us = sum(w["up_us"] - w["down_us"] for w in rows)
    active = sum(w["active_frames"] for w in rows)
    return dict(actions=list(ids), frames=count, duration_us=duration,
                fps=round(count * 1e6 / duration, 3),
                active_us=active_us, active_frames=active,
                active_fps=round(active * 1e6 / active_us, 3),
                done_interval_fps=round(len(gaps) * 1e6 / sum(gaps), 3) if gaps and min(gaps) > 0 else None,
                done_gaps=stats(gaps), late_frames=sum(w["late_frames"] for w in rows),
                drops=sum(w["drops"] for w in rows),
                unresolved=sum(len(w["unresolved_ids"]) for w in rows),
                first_fresh=stats([w["first_fresh_us"] for w in rows if w["first_fresh_us"] is not None]))


def dropped_ids(log):
    held = re.findall(r"fb-scan: held previous frame, (?:direct|composed) swap=(\d+)", log)
    lost = re.findall(r"MiniIOMobileFramebuffer: swap (\d+): [^\n]*dropped,", log)
    return set(map(int, held + lost))


def measure(log: str, locked=False) -> dict:
    errors = []
    markers = numbers(MARK, log)
    physical = numbers(PHYSICAL, log)
    if [n for n, at in markers] != list(range(1, 23)) or any(
            a[1] >= b[1] for a, b in zip(markers, markers[1:])):
        errors.append("Expected software DOWN markers 1..22 in time order")
    posts = sorted(numbers(POST, log), key=lambda p: p[4])
    # A complete scheduler message can interleave the word "accepted"
    # on another CPU. Join only the two literal halves around that exact
    # record, with the original verdict still present in the input log.
    ack_log = re.sub(r"(?<= acc)nabu-ui: seen=\d+ row=\d+ at=\d+ hot=\d+ fence=\d+\n(?=epted [01]\b)", "", log)
    accepted = {(kind, at) for kind, at, read, sent, ok in numbers(ACK, ack_log)
                if ok and at <= read <= sent}
    reads = numbers(r"tl: input read pid (\d+) consumed (\d+) samples at (\d+)", log)
    starts = numbers(r"tl: s (\d+) at (\d+)", log)
    submitted = dict(starts)
    frames = numbers(FRAME, log)
    by_id = {f[0]: f for f in frames}
    if len(starts) != len(submitted) or len(frames) != len(by_id):
        errors.append("Conflicting swap records")
    dropped = dropped_ids(log)
    periods = [p for i, p in numbers(r"fb-te: sample=(\d+) edge_us=\d+ period_us=(\d+)", log)
               if 16400 <= p <= 16900]
    windows = {}
    last_end = None
    for pos, (n, marker) in enumerate(markers):
        limit = markers[pos + 1][1] if pos + 1 < len(markers) else marker + 1000000
        inputs = [p for p in posts if marker <= p[4] < min(limit, marker + 1000000)]
        if (len(inputs) < 3 or inputs[0][0] != 1 or inputs[-1][0] != 3 or
                any(p[0] != 2 for p in inputs[1:-1]) or any(p[1] for p in inputs)):
            errors.append(f"{n}: missing or overlapping input")
            continue
        down, up = inputs[0][4], inputs[-1][4]
        moves = [p for p in inputs if p[0] == 2]
        linked = sum((2, p[4]) in accepted for p in moves)
        consumed = sum(count for pid, count, at in reads if down <= at < up + 500000)
        if consumed != len(inputs):
            errors.append(f"{n}: expected {len(inputs)} samples but saw {consumed} consumed")
        if not (linked and (1, down) in accepted and (3, up) in accepted):
            errors.append(f"{n}: input acceptance incomplete")
        left = n % 2 == 1
        xs = [p[2] for p in inputs]
        # The RAM-root rwtouch paces by elapsed time. Old runs delivered
        # 24 or 25 MOVE posts; a fixed 8 ms schedule delivers 29.
        if locked:
            # One up-and-back pull, sampled at 16 ms. Tiny transition
            # gestures 9 and 17 do not contribute to any comparison.
            ys = [p[3] for p in inputs]
            floor = 64224 if n in (9, 17) else 54394
            peak = ys.index(min(ys))
            # First two actions warm up the input path on either screen.
            # Exclude them from aggregates even on a slow first callback.
            max_us = 1000000 if n <= 2 else 500000
            if (any(x != 32768 for x in xs) or len(moves) != 24 or
                    not 384000 <= up - down <= max_us or
                    ys[0] != 64880 or ys[-1] != ys[0] or abs(min(ys)-floor) > 1 or
                    peak != 12 or ys[:13] != sorted(ys[:13], reverse=True) or
                    ys[12:] != sorted(ys[12:])):
                errors.append(f"{n}: unexpected return gesture")
        if n <= 2:
            continue
        if not locked and (len(moves) < 2 or xs[-2] != (5898 if left else 59637) or not 230000 <= up - down <= 350000
                or any(abs(p[3] - 45875) > 1 for p in inputs)
                or (xs[0], xs[-1]) != ((59637, 2160) if left else (5898, 63375))
                or xs != sorted(xs, reverse=left)):
            errors.append(f"{n}: unexpected 230 ms flick")
        end = up + 500000
        last_end = end
        if limit < end:
            errors.append(f"{n}: overlapping windows")
        # A held composed frame also emits tl: v, with write=0. Count only
        # actual writes. A skipped SWAP_ID alone is not proof of a drop.
        writes = [f for f in frames if down <= f[3] < end and f[9] and f[0] not in dropped]
        ids = {i for i, at in starts if down <= at < end}
        observed = {f[0] for f in writes} | ids
        known_lost = ids & dropped
        unknown = {i for i in ids - dropped if i not in by_id or not by_id[i][9]}
        if observed:
            lo, hi = min(observed), max(observed)
            if hi - lo > 1000:
                errors.append(f"{n}: implausible swap ID range")
            else:
                unknown.update(set(range(lo, hi + 1)) - submitted.keys() - dropped)
        gaps = [b[3] - a[3] for a, b in zip(writes, writes[1:])]
        fresh = [f for f in writes if submitted.get(f[0], -1) >= down]
        if unknown or (gaps and min(gaps) <= 0) or (
                (not fresh or not gaps) and not (locked and n in (9, 17))):
            errors.append(f"{n}: incomplete framebuffer telemetry")
        windows[n] = dict(down_us=down, up_us=up, window_us=end-down, direction="return" if locked else "left" if left else "right",
                          active_frames=sum(f[3] < up for f in writes),
                          moves=len(moves), accepted_moves=linked, consumed=consumed, frames=len(writes), fresh=len(fresh),
                          first_fresh_us=fresh[0][3]-down if fresh else None,
                          late_frames=sum(f[6] != 0 for f in writes), drops=len(known_lost),
                          unresolved_ids=sorted(unknown), gaps_us=gaps,
                          fps=round(len(writes) * 1e6 / (end-down), 3))
    mixed = [(kind, t) for kind, t in physical if markers and markers[0][1] <= t < (last_end or markers[-1][1])]
    if mixed:
        errors.append("Physical input during software benchmark")
    # Completion of the last action alone does not cover its 500 ms tail.
    clocks = [int(x) for x in re.findall(r"tl: h at (\d+)\b", log)]
    last_us = max(clocks + [f[3] for f in frames] + [t for _, t in starts], default=0)
    if last_end and last_us < last_end:
        errors.append("Capture ends before the last measurement window")
    if len(windows) != 20:
        errors.append("Expected 20 complete gesture windows")
    if re.search(r"panic\(cpu|crash SpringBoard|SpringBoard[^\n]*ends by signal|nabu-dcvs: aborted", log):
        errors.append("Unexpected stop or crash")
    low, high = aggregate(windows, LOW), aggregate(windows, HIGH)
    return dict(valid=not errors, errors=errors, marker_count=len(markers), physical_during=mixed,
                metric="completed framebuffer writes / seconds from DOWN through UP + 500 ms",
                last_telemetry_us=last_us, frequency_verified=False, period_us=median(periods) if periods else None,
                low=low, high=high, low_all=aggregate(windows, ALL_LOW),
                scenario="vertical_return" if locked else "horizontal_flicks", change_percent=None,
                windows={str(n): w for n, w in windows.items()})


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("log", type=Path)
    cli.add_argument("--locked", action="store_true")
    args = cli.parse_args()
    result = measure(args.log.read_text(errors="replace"), args.locked)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["valid"] else 1)
