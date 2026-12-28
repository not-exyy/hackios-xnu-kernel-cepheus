#!/usr/bin/env python3
"""Check RX2 kernel observations. Use venus-movie.py to verify the exported H.264 and its timeline."""
import argparse
import json
import re
import struct
from hashlib import sha256
from pathlib import Path


SENSORS = {1: "IMX586", 2: "IMX481", 3: "S5K3T1"}
SENSOR_STAGES = {15: 1, 16: 1, 17: 2, 18: 2, 19: 3, 20: 3}
HEADER = struct.Struct("<8sIIIIQ")


def check(ok, message):
    if not ok:
        raise ValueError(message)


def inspect(log, stage):
    lines = [s for s in log.splitlines() if s.startswith("venus")]
    result = {}
    cursor = 0

    def event(key, pattern):
        nonlocal cursor
        found = [i for i, line in enumerate(lines) if re.fullmatch(pattern, line)]
        result[key] = len(found) == 1 and found[0] >= cursor
        if result[key]:
            cursor = found[0] + 1
        return result[key]

    event("active", "venus-bus: verified=1")
    event("image", "venus: MDT staging=1 loaded_bytes=1099864 private_ram=1")
    event("reserved", fr"venus-live: stage={stage} mmcx=256 gcc_before=\S+ claim=1")
    if stage >= 4:
        event("nc", "venus-avc: nc=1")
    event("smmu", r"venus-smmu: idle=1 attach=1 confirmed=1 slot=\d+ context=\d+")
    event("bandwidth", "venus-mm: acquire=1 ok=1 held=2 uncertain=0")
    event("power", "venus-cc: on=1 held=1 fault=0 value=0")
    if stage in (6, 7, 8, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20):
        event("stream", "venus-cc: stream=1 iris_mhz=240 mm=0x23d200b6")
    event("domains", r"venus-cc: cmd=\S+ cfg=\S+ pll=0x[89a-f]\w{7} gdsc=0x[89a-f]\w{7}/0x[89a-f]\w{7}/0x[89a-f]\w{7}")
    event("wrapper", r"venus-live: wrapper=(0x[1-9a-f][0-9a-f]*) repeat=\1 verified=1")
    if stage >= 3:
        if stage >= 11:
            event("cp_table", "venus-cp: table=1 grant=1 rc=0 answer=0 uncertain=0")
            event("cp_data", "venus-cp: table=0 grant=1 rc=0 answer=0 uncertain=0")
            event("cp_map", r"venus-cp: mapped=1 sid=0x2304 iova=0x1000000 bytes=65536 slot=\d+ context=\d+")
            event("cp_ready", "venus-cp: ready=1 uncertain=0")
        event("crypto", "venus-pas: prepared=1 crypto=1 ready=1")
        event("pas", r"venus-pas: running=1 state=2 operation=\S+ rc=0 answer=0")
        event("init", r"venus-boot: cpu_ready=\S+ SYS_INIT sent=1")
        event("ack", r"venus-boot: SYS_INIT_DONE bytes=[1-9]\d* encoders=0x[0-9a-f]+ avc=1")
        event("avc", r"venus-live: ready=1 sent=1 done=1 encoders=0x[0-9a-f]+ hw_encoded=0")
        if stage >= 4:
            event("adopt", r"venus-avc: adopt=0 .*")
            if stage >= 11:
                event("host_power", "venus-avc: queued host_power=1 debug=0x18")
            event("requirements", r"venus-avc: requirements=1 slots=\d+ 1280x720 fps_request=30")
            if stage >= 5:
                event("buffers", r"venus-avc: publish=0 slots=(\d+) bound=\1")
            if stage in (6, 7, 8, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20):
                if stage >= 11:
                    event("persist", "venus-cp: persist=1 type=4 ns_slots=19")
                event("loaded", "venus-avc: phase=8 next=9 expected=0 cursor=20 rx=0x221001 bytes=16 rc=0 err=0")
                event("running", r"venus-avc: phase=9 next=10 expected=0 cursor=\d+ rx=0x221002 bytes=16 rc=0 err=0")
                if stage == 6:
                    event("ftb", r"venus-avc: control prepare=1 output_requests=8 us=\d+")
                    event("nv12", r"venus-avc: control nv12=1417216 cmd=(\d+)/\1 etb=0")
                    result["no_etb"] = not any("queued=etb" in x or "first_etb=" in x or
                                               x.startswith("venus-bench:") for x in lines)
                elif stage in (13, 14, 15, 16, 17, 18, 19, 20):
                    frames = 120 if stage % 2 else 1801 if stage == 14 else 1831
                    distinct = frames if stage <= 14 else r"[1-9]\d*"
                    event("stream_vcl", fr"venus-bench: sent={frames} ebd=\d+ received={frames} distinct={distinct} idr=[1-9]\d* .*")
                    event("stream_done", r"venus-bench: bytes=[1-9]\d* fps_milli=[1-9]\d* max_gap_us=[1-9]\d* eos=1 complete=1")
                    event("measured", fr"venus-pace: samples={frames} peak=\d+ minute_ok=[01]")
                else:
                    limit = stage - (11 if stage >= 11 else 7)
                    event("outputs", r"venus-avc: queued=8 first_etb=pending us=\d+")
                    event("limit", fr"venus-isolate: limit={limit} input=0x[0-9a-f]+ bytes=1417216 output=0x[0-9a-f]+")
                    if limit:
                        event("etb", r"venus-avc: queued=etb read=\d+ write=\d+")
                    else:
                        result["empty"] = not any("queued=etb" in x or "first VCL" in x for x in lines)
                    event("drain", fr"venus-isolate: eos_enqueued=1 frames={limit} read=\d+ write=\d+")
                    event("eos_done", "venus-avc: phase=11 next=12 expected=0 cursor=20 rx=0x221008 bytes=76 rc=0 err=0")
                    event("bounded", fr"venus-isolate: sent={limit} ebd=\d+ vcl={limit} idr={limit} eos=1 ok=1")
                    result["input_returned"] = sum(int(size) >= 80 and int(size) % 4 == 0
                        for size in re.findall(r"^venus-isolate: rx=0x221007 bytes=(\d+) rc=0 ", log, re.M)) == limit + 1
                    if limit:
                        result["idr"] = sum(bool(re.fullmatch(
                            r"venus-bench: first VCL nal=5 header=0x[0-9a-f]+ offset=\d+ bytes=[1-9]\d* flags=\S+ pts=33333 tag=\d+", x))
                            for x in lines) == 1
                    result["no_abort"] = not any(x.startswith(("venus-avc: abort_done=", "venus-avc: stopped",
                                                               "venus-avc: fault=")) for x in lines)
                for key, phase, cursor_after, reply, size in (
                    ("flush", 13, 20, "221006", 20),
                    ("stop", 14, 20, "221003", 16),
                    ("unload", 15, 16, "22100a", 16),
                    *((f"release_{i}", 16, i, "22100c", 24) for i in range(17, 21)),
                    ("end", 17, 20, "20007", 16),
                ):
                    after = phase if phase == 16 and cursor_after < 20 else phase + 1
                    event(key, f"venus-avc: phase={phase} next={after} expected=0 cursor={cursor_after} "
                               f"rx=0x{reply} bytes={size} rc=0 err=0")
            if stage == 5:
                event("samples", r"venus-bench: sent=120 ebd=\d+ received=120 distinct=120 idr=[1-9]\d* .*")
                event("eos", r"venus-bench: bytes=[1-9]\d* fps_milli=\d+ max_gap_us=\d+ eos=1 complete=1")
            if stage in SENSOR_STAGES:
                event("idle", fr"venus-sensor: idle=1 frames={frames} written={frames} skipped=0 late=0 odd=0")
                event("export", fr"venus-sensor: export=[1-9]\d* source={SENSOR_STAGES[stage]}")
                # A second export for a different source is also ambiguous.
                result["export"] &= sum(line.startswith("venus-sensor: export=") for line in lines) == 1
            event("closed", "venus-avc: closed=1")
        if stage >= 11:
            event("cp_reclaim", "venus-cp: table=0 grant=0 rc=0 answer=0 uncertain=0")
            event("cp_unshare", "venus-cp: table=1 grant=0 rc=0 answer=0 uncertain=0")
            event("cp_closed", "venus-cp: detached=1 released=1")
        event("shutdown", "venus-pas: idle=1 shutdown_rc=0 answer=0 restored=1")
    if stage >= 5:
        if stage in (6, 7, 8, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20):
            event("bank_idle", r"venus-smmu: bank=4 parked=1 exact_restore=0 cbar=\S+ cba2r=\S+ "
                               r"sctlr=\S+->0 ttbr0=0 ttbr1=0 tlb_synced=1 unmatched=1 s2cr=0x200ff")
        event("pool_released", "venus-avc: pool_released=1")
    if stage >= 4:
        event("nc_restored", "venus-avc: nc_restored=1")
    event("unvote", "venus-mm: acquire=0 ok=1 held=0 uncertain=0")
    event("cleanup", r"venus-live: detached=1 restored=1 fault=\S+ value=\S+ retained=0")
    result["no_clock_fault"] = "venus-live: detached=1 restored=1 fault=0 value=0 retained=0" in lines
    result["no_retained_mapping"] = not any("cleanup incomplete" in line for line in lines)
    return result


def report(path):
    manifest = json.loads((path / "kit-manifest.json").read_bytes())
    proof = json.loads((path / "camera-app-proof.json").read_bytes())
    stage = manifest["venus_stage"]
    check(stage in (2, 3, 4, 5, 6, 7, 8, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20) and manifest["venus_probe"] is True, "wrong Venus stage")
    check(manifest["openduet"]["storage"] == "read-only" and manifest["openduet"]["ram_load_only"] is True
          and [arg for arg in manifest["bootargs"].split() if arg.startswith("ufs_write=")] == ["ufs_write=0"]
          and [arg for arg in manifest["bootargs"].split() if arg.startswith("venus_stage=")] == [f"venus_stage={stage}"]
          and proof["ufs_write"] is False
          and proof["gpt_matches"] is True and proof["kernel_sha256"] == manifest["files"]["kernel.macho"]["sha256"],
          "wrong kernel or storage profile")
    captures = {}
    if stage in SENSOR_STAGES:
        source = SENSOR_STAGES[stage]
        sensor = SENSORS[source]
        # The original IMX586 kits predate the optional lens selector.
        check(manifest.get("venus_sensor", "IMX586") == sensor, "wrong Venus sensor")
        raw = path / "venus.raw"
        transfer_size = 0
        if raw.is_file():
            size = raw.stat().st_size
            with raw.open("rb") as stream:
                header = stream.read(HEADER.size)
            count = 120 if stage % 2 else 1831
            if header == HEADER.pack(b"VNSAVC01", 1280, 720, count, source, size):
                transfer_size = size
    times = (22, 42) if "camera-022s" in proof["captures"] else (45, 80)
    times = {13: (34, 48), 14: (101, 114)}.get(stage, times)
    if stage in SENSOR_STAGES:
        times = (39, 53) if stage % 2 else (110, 124)
    for sec in times:
        check(f"camera-{sec:03d}s" in proof["captures"], "missing camera capture")
        data = (path / f"camera-{sec:03d}s/kernel.log").read_bytes()
        captures[str(sec)] = dict(parked=b"parked=1 exact_restore=0" in data,
                                  log_sha256=sha256(data).hexdigest(),
                                  checks=inspect(data.decode(errors="replace"), stage))
        if stage in (5, 13, 14, 15, 16, 17, 18, 19, 20):
            metrics = re.findall(rb"^venus-bench: bytes=(\d+) fps_milli=(\d+) max_gap_us=(\d+) eos=1 complete=1$", data, re.M)
            if len(metrics) == 1:
                size, rate, gap = map(int, metrics[0])
                captures[str(sec)]["benchmark"] = dict(bytes=size, fps=rate/1000, max_gap_ms=gap/1000,
                                                       test_pattern=stage <= 14, recording=stage >= 15,
                                                       stable=stage in (14, 16, 18, 20) and 29900 <= rate <= 30100 and gap <= 50000
                                                       and re.findall(rb"^venus-pace: samples=(\d+) peak=\d+ minute_ok=([01])$", data, re.M)
                                                       == [(b"1801" if stage == 14 else b"1831", b"1")])
        if stage in SENSOR_STAGES:
            checks = captures[str(sec)]["checks"]
            expected = f"venus-sensor: export={transfer_size} source={source}".encode()
            # venus_sensor_store appends one 24-byte record per VCL payload.
            benchmark = captures[str(sec)].get("benchmark")
            checks["transfer"] = (checks["export"] and expected in data.splitlines() and benchmark is not None
                                  and transfer_size == HEADER.size + count * 24 + benchmark["bytes"])
    passed = all(all(c["checks"].values()) for c in captures.values())
    return dict(stage=stage, kernel_sha256=proof["kernel_sha256"], captures=captures,
                encoding_tested=passed and stage in (5, 8, 12, 13, 14, 15, 16, 17, 18, 19, 20),
                fps_measured=passed and stage in (5, 13, 14, 15, 16, 17, 18, 19, 20) and all("benchmark" in c for c in captures.values()),
                stable_minute=passed and stage in (14, 16, 18, 20) and all(c.get("benchmark", {}).get("stable") for c in captures.values()),
                passed=passed)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    result = report(parser.parse_args().session)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["passed"] else 1)
