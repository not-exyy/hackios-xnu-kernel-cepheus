#!/usr/bin/env python3
"""Receive one-way JSONL telemetry from the cepheus RAM Linux serial gadget."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import selectors
import stat
import termios
import time
import tty


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", type=Path, help="explicit serial device, for example /dev/cu.usbmodem…")
    parser.add_argument("out", type=Path, help="new evidence directory")
    parser.add_argument("--seconds", type=int, default=300)
    parser.add_argument("--manifest", type=Path, help="archive the boot kit manifest alongside the stream")
    args = parser.parse_args()
    if not 1 <= args.seconds <= 600:
        parser.error("capture duration must be between 1 and 600 seconds")
    if not stat.S_ISCHR(args.device.stat().st_mode):
        parser.error("device must be an explicit serial character device")
    manifest = args.manifest.read_bytes() if args.manifest else None
    args.out.mkdir(parents=True, exist_ok=False)
    if manifest is not None:
        (args.out / "kit-manifest.json").write_bytes(manifest)

    started = time.monotonic()
    result = {"device": str(args.device), "started_unix": time.time(),
              "requested_seconds": args.seconds, "records": 0, "invalid_lines": 0,
              "boot_seen": False, "end_seen": False, "host_commands_sent": 0}
    pending = b""
    fd = None
    previous = None
    selector = selectors.DefaultSelector()
    try:
        # This receiver never writes commands or acknowledgements to the phone.
        fd = os.open(args.device, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
        previous = termios.tcgetattr(fd)
        tty.setraw(fd, termios.TCSANOW)
        selector.register(fd, selectors.EVENT_READ)
        with (args.out / "stream.raw").open("wb") as raw, (args.out / "events.jsonl").open("w") as events:
            while time.monotonic() - started < args.seconds and not result["end_seen"]:
                remaining = args.seconds - (time.monotonic() - started)
                if not selector.select(max(0, min(1, remaining))):
                    continue
                try:
                    chunk = os.read(fd, 65536)
                except BlockingIOError:
                    continue
                if not chunk:
                    result["reason"] = "serial_eof"
                    break
                raw.write(chunk)
                raw.flush()
                pending += chunk
                while b"\n" in pending:
                    line, pending = pending.split(b"\n", 1)
                    try:
                        record = json.loads(line)
                        if not isinstance(record, dict) or not isinstance(record.get("kind"), str):
                            raise ValueError("missing record kind")
                    except (UnicodeDecodeError, ValueError):
                        result["invalid_lines"] += 1
                        continue
                    result["records"] += 1
                    result["boot_seen"] |= record.get("kind") == "boot" and record.get("board") == "cepheus"
                    result["end_seen"] |= record.get("kind") == "end"
                    events.write(json.dumps({"host_elapsed": time.monotonic() - started, "record": record}) + "\n")
                    events.flush()
                if len(pending) > 1024 * 1024:
                    raise ValueError("unterminated telemetry line exceeds 1 MiB")
            result.setdefault("reason", "device_end" if result["end_seen"] else "capture_timeout")
    except KeyboardInterrupt:
        result["reason"] = "interrupted"
    except Exception as error:
        result["reason"] = "receiver_error"
        result["error"] = str(error)
    finally:
        selector.close()
        if fd is not None:
            try:
                if previous is not None:
                    termios.tcsetattr(fd, termios.TCSANOW, previous)
            except OSError as error:
                result["restore_termios_error"] = str(error)
            finally:
                os.close(fd)
        result["elapsed_seconds"] = time.monotonic() - started
        result["trailing_bytes"] = len(pending)
        result["files"] = {p.name: {"bytes": p.stat().st_size,
                             "sha256": hashlib.sha256(p.read_bytes()).hexdigest()}
                           for p in args.out.iterdir() if p.is_file()}
        (args.out / "capture.json").write_text(json.dumps(result, indent=2) + "\n")
    print(args.out / "capture.json")
    return 0 if result["reason"] == "device_end" and result["boot_seen"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
