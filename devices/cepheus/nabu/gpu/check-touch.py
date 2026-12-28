#!/usr/bin/env python3
"""Summarize physical ST FTM5 evidence in one Mi 9 kernel.log, without a device.

The driver logs only its first 24 decoded contacts. Both injected input and real
events reach 'tl: p'. A controller record is required for a physical track.
Line numbers are one-based. Absence of a record is not proof of no activity.
"""
import argparse
import json
from pathlib import Path
import re


CONTACT = re.compile(r"ftm5: contact (\d+) type ([123]) x (\d+) y (\d+)\b")
POST = re.compile(r"tl: p ([123]) (\d+) (\d+) (\d+) at (\d+)\b")
READ = re.compile(r"tl: input read pid (\d+) consumed ([1-9]\d*) samples at (\d+)\b")
SENT = re.compile(r"tl: i ([123]) posted (\d+) read (\d+) sent (\d+).*?accepted ([01])\b")
FIFO = re.compile(r"ftm5: fifo (early|ui) (\d+) pending=([01]): ((?:[0-9a-f]{2} ){7}[0-9a-f]{2})\b", re.I)
ERROR = re.compile(r"\b(?:fail(?:ed|ures?)?(?![=\w])|errors?|NACK|timeout|cannot|not starting|"
                   r"stopping|invalid|denied|timed out|mismatch|refused|rejected|unable)\b|\b(?:failed|dropped_reads)=[1-9]\d*\b|"
                   r"\b(?:eligible|asserted|driven_high|otg_inactive|haptic_inactive)=0\b|AVDD RPMh:", re.I)
RWT = re.compile(r"^(?:\$\s+)?(?:exec\s+)?(?:/\S*/)?rwtouch(?:\s|$)")
RATE = re.compile(r"nabu-dcvs: load seq=(\d+) row=([12]) .*?verdict=0 measured_hz=(\d+)\b")


# Kernel logging and the userland input reporter share one character stream.
# A complete kernel line can land inside one send report. Decode only the
# unambiguous single-MOVE form. Never infer a missing digit or acceptance bit.
INTERRUPT = re.compile(r"(?:tl: p 2 \d+ \d+ \d+ at (\d+)|"
                       r"nabu-rate: phase=\d+ seq=\d+ row=\d+ at=(\d+) event=\d+ fence=\d+)\Z")
SINGLE_MOVE = re.compile(r"tl: i 2 posted (\d+) read (\d+) sent (\d+) "
                         r"\(1 of 1 read, \d+ moves skipped so far\) accepted ([01])")


def separate_input_lines(lines, start):
    """Return a parse view and reversible offsets. Keep the raw evidence intact."""
    view, splits = list(lines), []
    for i in range(start, len(lines) - 1):
        if not lines[i].startswith("t") or not (inner := INTERRUPT.search(lines[i])):
            continue
        cut = inner.start()
        if not cut or not lines[i + 1] or view[i] != lines[i]:
            continue
        outer = lines[i][:cut] + lines[i + 1]
        m = SINGLE_MOVE.fullmatch(outer)
        if not m:
            continue
        posted, read, sent, accepted = map(int, m.groups())
        at = int(inner[1] or inner[2])
        if not posted <= read <= sent <= at:
            continue
        # The complete embedded line keeps its line number. The second line
        # gets the exact prefix that was interrupted. Inverting this splice
        # must reproduce both input lines, including both terminating LFs.
        view[i], view[i + 1] = inner[0], outer
        splits.append(dict(line=i + 1, prefix_bytes=cut, posted_us=posted, accepted=accepted,
                           interrupt="post" if inner[1] else "rate", interrupt_us=at))
    return view, splits


def trace_limit(words):
    """Only the physical DCVS benchmark may extend the 96-record UI trace."""
    setting = [w for w in words if w.partition("=")[0] == "ftm5_trace"]
    if setting == ["ftm5_trace=96"]:
        return 96
    if (setting == ["ftm5_trace=512"] and len(words) == len({w.partition("=")[0] for w in words}) and
            {"a640_physical=1", "a640_bench=1", "a640_dcvs=2"}.issubset(words) and
            not any(w.startswith(("a640_ui_only=", "a640_soak=")) for w in words)):
        return 512
    return None


def tracks(events):
    active, complete = {}, []
    for e in events:
        finger = e["id"]
        if e["type"] == 1:
            active[finger] = {"id": finger, "down_line": e["line"], "moves": 0}
        elif finger in active:
            if e["type"] == 2:
                active[finger]["moves"] += 1
            else:
                complete.append(dict(active.pop(finger), up_line=e["line"]))
    return complete, sorted(active)


def fifo_sequences(lines, start, *, unfinished=None):
    """Match UI FIFO packets to their input posts, read batches and accepted sends.

    Mirror ftm5_cepheus_report.h. UP carries the last slot position. A missing
    packet, controller reset or gesture continuation cannot close a track.
    """
    active, complete = {}, []
    unread, delivered = [], {}
    expected = None
    last_number = 0
    for n, line in enumerate(lines[start:], start + 1):
        if (m := FIFO.search(line)):
            expected = None
            if m[1].lower() != "ui":
                continue
            number, pending, data = int(m[2]), int(m[3]), bytes.fromhex(m[4])
            if number != last_number + 1:
                active.clear()
            last_number = number
            if pending:
                continue
            if data[0] == 3:
                active.clear()
            event, finger, kind = data[0] >> 4, data[1] >> 4, data[1] & 15
            if event not in (1, 2, 3) or finger >= 10 or kind not in (1, 2, 4, 5):
                continue
            if event == 3 or kind == 5:
                if finger not in active:
                    continue
                points = active.pop(finger)
                x, y = points[-1]["x"], points[-1]["y"]
                action = 3
                complete.append(points)
            else:
                points = active.setdefault(finger, [])
                action = 2 if points else 1
                x = min(data[2] | ((data[3] & 15) << 8), 1079) * 65535 // 1079
                y = min((data[4] << 4) | (data[3] >> 4), 2339) * 65535 // 2339
            expected = dict(line=n, fifo=number, type=action, id=finger, x=x, y=y)
            points.append(expected)
        elif (m := POST.search(line)):
            kind, finger, x, y, at = map(int, m.groups())
            if (expected and n - expected["line"] <= 12 and
                    (kind, finger, x, y) == tuple(expected[k] for k in ("type", "id", "x", "y"))):
                expected.update(post_line=n, posted_us=at)
                unread.append(expected)
            else:
                unread.append(None)
            expected = None
        elif (m := READ.search(line)):
            pid, count, at = map(int, m.groups())
            # The input queue is FIFO. A read may consume several moves at once.
            if count <= len(unread):
                for e in unread[:count]:
                    if e and e["posted_us"] <= at:
                        e.update(input_line=n, input_us=at, pid=pid)
                        delivered[e["type"], e["posted_us"]] = e
            del unread[:count]
        elif (m := SENT.search(line)):
            kind, at, read, sent, ok = map(int, m.groups())
            e = delivered.pop((kind, at), None)
            if e and e["input_us"] <= read <= sent:
                e.update(accepted=bool(ok), sent_line=n, read_us=read, sent_us=sent)

    results, verified = [], []
    for points in complete:
        down, up = points[0], points[-1]
        times = [e["posted_us"] for e in points if "posted_us" in e]
        linked = [e for e in points if e.get("accepted")]
        summary = dict(id=down["id"], down=down, up=up, moves=len(points) - 2,
                       posted_events=len(times), read_events=sum("input_us" in e for e in points),
                       accepted_events=len(linked), accepted_moves=sum(e["type"] == 2 for e in linked))
        if "posted_us" in down and "posted_us" in up and times == sorted(times):
            summary["duration_us"] = up["posted_us"] - down["posted_us"]
        results.append(summary)
        # A coalesced MOVE can lack its own send. Count it only as read,
        # and require an accepted MOVE from the same finger and batch.
        batches = {e["input_line"] for e in linked if e["type"] == 2}
        if ("duration_us" in summary and down.get("accepted") and up.get("accepted")
                and len(times) == len(points)
                and all(e.get("accepted") or ("accepted" not in e and e.get("input_line") in batches)
                        for e in points[1:-1])):
            verified.append(summary)
    if unfinished is not None:
        # Keep the raw prefix for in-contact clock evidence. Never promote
        # an incomplete controller trace to a full FIFO sequence.
        unfinished.extend(active.values())
    return results, verified


def summarize(log):
    """Report observed facts, keeping physical contacts separate from UI activity."""
    if isinstance(log, bytes):
        log = log.decode("utf-8", "replace")
    # Binary diagnostic strings can contain VT. Match grep/nl physical line numbers.
    lines = log.split("\n")
    boots = [i for i, line in enumerate(lines) if line.startswith("cmdline:")]
    start = boots[-1] if boots else 0
    lines, splits = separate_input_lines(lines, start)
    arg = re.search(r"\btouchscreen=(\d+)\b", lines[start]) if boots else None
    touch = int(arg[1]) if arg else None
    words = lines[start].split() if boots else []
    limit = trace_limit(words)
    fifo = {"early": 0, "ui": 0, "ui_limit": limit, "pointer_packets": 0, "last_trace": None}
    ready = boost = in_rc = rc_seen = False
    ready_line = None
    commands, contacts, errors, high_lines = [], [], [], []
    # Other touchscreen experiments may use different boot arguments. Enforce
    # the complete numbered trace for the GPU benchmark, including status packets.
    validate_fifo = "a640_physical=1" in words or "ftm5_trace=512" in words
    if limit is None and validate_fifo:
        errors.append(dict(line=start + 1, message="Unsupported FTM5 trace profile"))
    post = high = None
    reads, accepted = [], {}
    for n, line in enumerate(lines[start:], start + 1):
        text = line.strip()
        if text.startswith("=== "):
            in_rc = bool(re.fullmatch(r"=== (?:/\w+)?/etc/rc ===", text))
            rc_seen |= in_rc
        if RWT.match(text) and (in_rc or text.startswith("$")):
            commands.append(n)
        if text.startswith("$ exec /sbin/launchd"):
            in_rc = False

        # A pair of valid measured transitions brackets log lines only. It
        # cannot establish the exact GPU frequency at the instant of touch.
        m = RATE.search(line)
        if m:
            seq, row, hz = map(int, m.groups())
            if row == 1 and high and seq == high[0] + 1 and abs(hz - 257000000) <= 10000000:
                high_lines.extend(e["line"] for e in contacts if high[1] < e["line"] < n)
            high = (seq, n) if row == 2 and abs(hz - 345000000) <= 10000000 else None
        if "nabu-dcvs: aborted" in line or "nabu-dcvs: HFI rejected" in line:
            high = None

        if (m := POST.search(line)):
            post = (n, *map(int, m.groups()))
        if (m := READ.search(line)):
            reads.append(int(m[3]))
        if (m := SENT.search(line)):
            kind, at, read, sent, ok = map(int, m.groups())
            if ok and at <= read <= sent:
                accepted[kind, at] = read
        if "ftm5: " not in line:
            continue
        msg = line.split("ftm5: ", 1)[1]
        if msg.startswith(("Linux probe ready,", "native touch ready,")):
            ready, ready_line = True, n
        # Older kernels recorded only the actual pad status (rt).
        if msg.startswith("stage=boost_start driven_high=1 rt=01") and "asserted=0" not in msg:
            boost = True
        if ERROR.search(msg):
            errors.append({"line": n, "message": msg[:200]})
        if msg.startswith("trace polls="):
            fifo["last_trace"] = {k: int(v, 0) for k, v in
                                  re.findall(r"(\w+)=(0x[\da-fA-F]+|\d+)", msg)}
        m = FIFO.search(line)
        # A kernel FIFO record may interrupt an unrelated userland line.
        if validate_fifo and "ftm5: fifo " in line and (
                line.count("ftm5: fifo ") != 1 or not m or line[m.end():].strip()):
            errors.append(dict(line=n, message="Malformed FTM5 FIFO record"))
        if m:
            stream = m[1].lower()
            fifo[stream] += 1
            if validate_fifo and limit is not None:
                cap = limit if stream == "ui" else 16
                if m[2] != str(fifo[stream]) or fifo[stream] > cap:
                    errors.append(dict(line=n, message=f"Invalid FTM5 {stream} sequence or limit"))
            data = bytes.fromhex(m[4])
            # See ftm5_cepheus_report.h. Gesture continuations can resemble touches.
            if (m[3] == "0" and data[0] >> 4 in (1, 2, 3) and data[1] >> 4 < 10
                    and data[1] & 15 in (1, 2, 4)):
                fifo["pointer_packets"] += 1
        if (m := CONTACT.search(line)):
            finger, kind, x, y = map(int, m.groups())
            if finger >= 10 or max(x, y) > 65535:
                errors.append({"line": n, "message": "invalid FTM5 point"})
                continue
            e = dict(line=n, id=finger, type=kind, x=x, y=y)
            # darwin_touch_post() logs before report_event() prints the contact.
            if post and n - post[0] <= 12 and post[1:5] == (kind, finger, x, y):
                e["posted_us"] = post[5]
            post = None
            contacts.append(e)

    for e in contacts:
        at = e.get("posted_us")
        until = accepted.get((e["type"], at))
        if until is not None:
            e["accepted"] = True
            e["input_read_in_window"] = any(at <= t <= until for t in reads)
    linked = sum(bool(e.get("input_read_in_window")) for e in contacts)
    complete, open_ids = tracks(contacts)
    fifo_tracks, fifo_accepted_tracks = fifo_sequences(lines, start)
    if validate_fifo and errors:
        fifo_accepted_tracks = []
    physical = bool(fifo_accepted_tracks) or any(e["type"] in (1, 2) for e in contacts)
    if complete or fifo_accepted_tracks:
        verdict = "physical_sequence"
    elif physical:
        verdict = "physical_contact"
    elif touch == 0:
        verdict = "touch_disabled"
    elif commands:
        verdict = "rwtouch_without_confirmed_contact"
    elif ready:
        verdict = "ready_without_confirmed_contact"
    else:
        verdict = "no_confirmed_contact"
    return dict(verdict=verdict, touchscreen=touch, ready=ready, ready_line=ready_line,
                boost=boost, fifo=fifo, interleaved_moves=splits,
                physical_contact=physical, contacts=contacts, complete_tracks=complete,
                open_ids_in_trace=open_ids, contact_log_limit_reached=len(contacts) >= 24,
                fifo_tracks=fifo_tracks, fifo_accepted_tracks=fifo_accepted_tracks,
                input_linked=bool(linked or fifo_accepted_tracks), linked_contacts=linked, input_reads=len(reads),
                matched_posts=sum("posted_us" in e for e in contacts),
                accepted_contacts=sum(bool(e.get("accepted")) for e in contacts),
                rc_seen=rc_seen, rwtouch=bool(commands), rwtouch_command_lines=commands,
                contacts_between_345_and_257_lines=high_lines, errors=errors,
                cmdlines_seen=len(boots))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    print(json.dumps(summarize(parser.parse_args().log.read_bytes()), indent=2, ensure_ascii=False))
