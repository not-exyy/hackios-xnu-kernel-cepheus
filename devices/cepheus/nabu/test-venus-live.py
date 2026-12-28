#!/usr/bin/env python3
"""Synthetic log checks. Never use fixtures as device evidence."""
from importlib.util import find_spec
from pathlib import Path
import json
import runpy
import struct
from tempfile import TemporaryDirectory

live = runpy.run_path(str(Path(__file__).with_name("venus-live-report.py")))
inspect, report = live["inspect"], live["report"]
movie = runpy.run_path(str(Path(__file__).with_name("venus-movie.py"))) if find_spec("av") else None
sample = """venus-bus: verified=1
venus: MDT staging=1 loaded_bytes=1099864 private_ram=1
venus-live: stage=3 mmcx=256 gcc_before=0x80000003/0x80000000 claim=1
venus-smmu: idle=1 attach=1 confirmed=1 slot=6 context=4
venus-mm: acquire=1 ok=1 held=2 uncertain=0
venus-cc: on=1 held=1 fault=0 value=0
venus-cc: cmd=0 cfg=0x103 pll=0x80000005 gdsc=0x80226000/0x80226000/0x80226000
venus-live: wrapper=0x50010000 repeat=0x50010000 verified=1
venus-pas: prepared=1 crypto=1 ready=1
venus-pas: running=1 state=2 operation=0xc08 rc=0 answer=0
venus-boot: cpu_ready=0x1 SYS_INIT sent=1
venus-boot: SYS_INIT_DONE bytes=24 encoders=0x2 avc=1
venus-live: ready=1 sent=1 done=1 encoders=0x2 hw_encoded=0
venus-pas: idle=1 shutdown_rc=0 answer=0 restored=1
venus-mm: acquire=0 ok=1 held=0 uncertain=0
venus-live: detached=1 restored=1 fault=0 value=0 retained=0
"""
assert all(inspect(sample, 3).values())
lines = sample.splitlines(keepends=True)
for line in lines:
    assert not all(inspect(sample.replace(line, ""), 3).values())
    assert not all(inspect(sample + line, 3).values())
assert not all(inspect("".join(reversed(lines)), 3).values())
assert not all(inspect(sample + "venus-live: cleanup incomplete\n", 3).values())
assert not all(inspect(sample.replace("avc=1", "avc=0"), 3).values())
assert not all(inspect(sample.replace("0x80226000", "0x226000", 1), 3).values())
assert all(inspect("".join(lines[:8] + lines[-2:]).replace("stage=3", "stage=2"), 2).values())
q = sample.replace("stage=3", "stage=4").replace("venus-smmu:", "venus-avc: nc=1\nvenus-smmu:")
q = q.replace("venus-pas: idle=", "venus-avc: adopt=0 ctrl=0x1\n"
              "venus-avc: requirements=1 slots=20 1280x720 fps_request=30\n"
              "venus-avc: closed=1\nvenus-pas: idle=")
q = q.replace("venus-mm: acquire=0", "venus-avc: nc_restored=1\nvenus-mm: acquire=0")
assert all(inspect(q, 4).values())
q = q.replace("stage=4", "stage=5").replace("venus-avc: closed=1",
    "venus-avc: publish=0 slots=20 bound=20\n"
    "venus-bench: sent=120 ebd=121 received=120 distinct=120 idr=1 configs=1 empty=0 untagged=0\n"
    "venus-bench: bytes=999 fps_milli=29000 max_gap_us=50000 eos=1 complete=1\n"
    "venus-avc: closed=1")
q = q.replace("venus-avc: nc_restored=1", "venus-avc: pool_released=1\nvenus-avc: nc_restored=1")
assert all(inspect(q, 5).values())  # success of transfer is independent of throughput
for word in ("bound=20", "received=120", "distinct=120", "idr=1", "eos=1", "pool_released=1"):
    assert not all(inspect(q.replace(word, word.split("=")[0]+"=0"), 5).values())
control = q.replace("stage=5", "stage=6")
control = control.replace("venus-cc: cmd=", "venus-cc: stream=1 iris_mhz=240 mm=0x23d200b6\nvenus-cc: cmd=")
control = control.replace("venus-avc: pool_released=",
    "venus-smmu: bank=4 parked=1 exact_restore=0 cbar=0->0x1f300 cba2r=0->0x1 "
    "sctlr=0x12ff6702->0 ttbr0=0 ttbr1=0 tlb_synced=1 unmatched=1 s2cr=0x200ff\nvenus-avc: pool_released=")
control = (control[:control.index("venus-bench: sent=")] +
    "venus-avc: phase=8 next=9 expected=0 cursor=20 rx=0x221001 bytes=16 rc=0 err=0\n"
    "venus-avc: phase=9 next=10 expected=0 cursor=20 rx=0x221002 bytes=16 rc=0 err=0\n"
    "venus-avc: control prepare=1 output_requests=8 us=1\n"
    "venus-avc: control nv12=1417216 cmd=266/266 etb=0\n"
    "venus-avc: phase=13 next=14 expected=0 cursor=20 rx=0x221006 bytes=20 rc=0 err=0\n"
    "venus-avc: phase=14 next=15 expected=0 cursor=20 rx=0x221003 bytes=16 rc=0 err=0\n"
    "venus-avc: phase=15 next=16 expected=0 cursor=16 rx=0x22100a bytes=16 rc=0 err=0\n"
    "venus-avc: phase=16 next=16 expected=0 cursor=17 rx=0x22100c bytes=24 rc=0 err=0\n"
    "venus-avc: phase=16 next=16 expected=0 cursor=18 rx=0x22100c bytes=24 rc=0 err=0\n"
    "venus-avc: phase=16 next=16 expected=0 cursor=19 rx=0x22100c bytes=24 rc=0 err=0\n"
    "venus-avc: phase=16 next=17 expected=0 cursor=20 rx=0x22100c bytes=24 rc=0 err=0\n"
    "venus-avc: phase=17 next=18 expected=0 cursor=20 rx=0x20007 bytes=16 rc=0 err=0\n" +
    control[control.index("venus-avc: closed="):])
assert all(inspect(control, 6).values())
assert not all(inspect(control + "venus-avc: queued=etb\n", 6).values())
for line in control.splitlines(keepends=True):
    assert not all(inspect(control.replace(line, ""), 6).values()), line
    assert not all(inspect(control + line, 6).values()), line
for old, new in (("ttbr0=0", "ttbr0=1"), ("tlb_synced=1", "tlb_synced=0"),
                 ("cmd=266/266", "cmd=265/266"), ("etb=0", "etb=1")):
    assert not all(inspect(control.replace(old, new), 6).values())
def isolated(n):
    base = control.replace("stage=6", f"stage={7+n}")
    prefix = base[:base.index("venus-avc: control prepare=")]
    suffix = base[base.index("venus-avc: phase=13"):]
    return (prefix +
        "venus-avc: queued=8 first_etb=pending us=100\n"
        f"venus-isolate: limit={n} input=0x25b01000 bytes=1417216 output=0x265d9000\n" +
        ("venus-avc: queued=etb read=266 write=282\n"
         "venus-isolate: rx=0x221007 bytes=80 rc=0 flags=0 filled=0 in=9 out=0 iova=0x25b01000\n"
         "venus-bench: first VCL nal=5 header=0x65 offset=32 bytes=325 flags=0x30 pts=33333 tag=9\n"
         if n else "") +
        f"venus-isolate: eos_enqueued=1 frames={n} read=282 write=298\n"
        f"venus-isolate: rx=0x221007 bytes=80 rc=0 flags=0 filled=0 in={9+n} out=0 iova=0x25c61000\n"
        "venus-avc: phase=11 next=12 expected=0 cursor=20 rx=0x221008 bytes=76 rc=0 err=0\n"
        f"venus-isolate: sent={n} ebd={1+n} vcl={n} idr={n} eos=1 ok=1\n" + suffix)

for n in (0, 1):
    record = isolated(n)
    assert all(inspect(record, 7+n).values()), inspect(record, 7+n)
    assert not all(inspect(record, 8-n).values())
    assert not all(inspect(record + "venus-avc: abort_done=1\n", 7+n).values())
    assert not all(inspect(record.replace("ok=1", "ok=0"), 7+n).values())
    assert not all(inspect(record.replace("0x221007", "0x221008"), 7+n).values())
assert not all(inspect(isolated(1).replace("nal=5", "nal=1"), 8).values())

frames = {13: 120, 14: 1801, 15: 120, 16: 1831, 17: 120, 18: 1831, 19: 120, 20: 1831}
times = {13: (34, 48), 14: (101, 114), 15: (39, 53), 16: (110, 124),
         17: (39, 53), 18: (110, 124), 19: (39, 53), 20: (110, 124)}
sources = {15: 1, 16: 1, 17: 2, 18: 2, 19: 3, 20: 3}
sensors = {1: ("IMX586", 0, "4000x3000", "0586"),
           2: ("IMX481", 0, "4656x2608", "0481"),
           3: ("S5K3T1", 1, "2592x1940", "3141")}
minutes = {14, 16, 18, 20}


def secure(stage):
    n = int(stage != 11)
    text = isolated(n).replace(f"stage={7+n}", f"stage={stage}")
    text = text.replace("venus-pas: prepared=",
        "venus-cp: table=1 grant=1 rc=0 answer=0 uncertain=0\n"
        "venus-cp: table=0 grant=1 rc=0 answer=0 uncertain=0\n"
        "venus-cp: mapped=1 sid=0x2304 iova=0x1000000 bytes=65536 slot=7 context=5\n"
        "venus-cp: ready=1 uncertain=0\nvenus-pas: prepared=")
    text = text.replace("venus-avc: requirements=", "venus-avc: queued host_power=1 debug=0x18\nvenus-avc: requirements=")
    text = text.replace("venus-avc: phase=8", "venus-cp: persist=1 type=4 ns_slots=19\nvenus-avc: phase=8")
    text = text.replace("venus-pas: idle=",
        "venus-cp: table=0 grant=0 rc=0 answer=0 uncertain=0\n"
        "venus-cp: table=1 grant=0 rc=0 answer=0 uncertain=0\n"
        "venus-cp: detached=1 released=1\nvenus-pas: idle=")
    if stage >= 13:
        count = frames[stage]
        # A camera viewing a static scene can produce repeated VCLs.
        distinct = count if stage < 15 else count - 1
        text = (text[:text.index("venus-avc: queued=8")] +
            f"venus-bench: sent={count} ebd={count+1} received={count} distinct={distinct} idr=4 configs=0 empty=1 untagged=0\n"
            f"venus-bench: bytes={count*64} fps_milli=30000 max_gap_us=37000 eos=1 complete=1\n"
            f"venus-pace: samples={count} peak=473 minute_ok={int(stage in minutes)}\n" +
            text[text.index("venus-avc: phase=13"):])
        if stage in sources:
            text = text.replace("venus-avc: closed=1",
                f"venus-sensor: idle=1 frames={count} written={count} skipped=0 late=0 odd=0\n"
                f"venus-sensor: export={32+count*(24+64)} source={sources[stage]}\nvenus-avc: closed=1")
    return text


for stage in range(11, 21):
    text = secure(stage)
    assert all(inspect(text, stage).values()), inspect(text, stage)
    for line in text.splitlines(keepends=True):
        if line.startswith(("venus-cp:", "venus-sensor:", "venus-pace:", "venus-bench: sent=")):
            assert not all(inspect(text.replace(line, ""), stage).values())
            assert not all(inspect(text + line, stage).values())
    assert not all(inspect(text.replace("uncertain=0", "uncertain=1"), stage).values())
    assert not all(inspect(text.replace("type=4", "type=5"), stage).values())
    if stage >= 13:
        count = frames[stage]
        assert not all(inspect(text.replace("distinct=", "wrong="), stage).values())
        for field in ("sent", "received", "samples"):
            assert not all(inspect(text.replace(f"{field}={count}", f"{field}={count-1}"), stage).values())
        distinct = count if stage < 15 else count - 1
        assert not all(inspect(text.replace(f"distinct={distinct}", "distinct=0"), stage).values())
        if stage < 15:
            assert not all(inspect(text.replace(f"distinct={count}", f"distinct={count-1}"), stage).values())
        else:
            # Re-labelling either a pattern run or another lens cannot satisfy the stage.
            for other in frames:
                if other != stage:
                    changed = secure(other).replace(f"stage={other}", f"stage={stage}")
                    assert not all(inspect(changed, stage).values()), (stage, other)
            if stage in minutes:
                assert not all(inspect(text.replace("1831", "1801"), stage).values())
            for old, new in (("idle=1 frames=", "idle=0 frames="), (f"frames={count}", f"frames={count-1}"),
                             (f"written={count}", f"written={count-1}"), ("skipped=0", "skipped=1"),
                             ("late=0", "late=1"), ("odd=0", "odd=1"), (f"source={sources[stage]}", "source=0")):
                assert not all(inspect(text.replace(old, new), stage).values())
            export = next(line for line in text.splitlines(keepends=True) if line.startswith("venus-sensor: export="))
            assert not all(inspect(text.replace(export, "") + export, stage).values())


def synthetic_transfer(stage):
    # The payload is a placeholder. Only header, timing and log correlation
    # are exercised here. The movie self-test separately encodes and decodes.
    count = frames[stage]
    raw = bytearray(struct.pack("<8sIIIIQ", b"VNSAVC01", 1280, 720, count, sources[stage], 32+88*count))
    for i in range(count):
        start = 10**7 + i*10**6//30
        end = start + 20000 + (3667 if i == 1 else 0)
        raw += struct.pack("<IIQQ", 64, i, start, end) + bytes(64)
    return raw


def check_movie_evidence(root, stage, sample, captures):
    source, capture, arrival, units = movie["parse"]((root / "venus.raw").read_bytes())
    sensor, mode, size, chip = sensors[source]
    count = frames[stage]
    assert source == sources[stage] and len(units) == count and movie["SOURCES"][source] == sensor
    settle = 19 if sensor == "S5K3T1" else 14
    sample += (f"camera: session 1 start source=sensor sensor={sensor} mode={mode} size={size} settle={settle}\n"
               f"camera: the module sensor's chip ID: 0x{chip} (as Android expects)\n"
               f"venus-bench: start_us=1 first_us={arrival[0]} last_us={arrival[-1]} eos_us={arrival[-1]+1}\n")
    for folder in captures:
        (root / folder / "kernel.log").write_text(sample)
    evidence = dict(source_id=source, frames=count, distinct_y_images=count, annex_b_bytes=count*64,
                    arrival=movie["cadence"](arrival), steady_30fps_one_minute_or_more=stage in minutes)

    def verify(**changes):
        return movie["hardware_proof"](root, {**evidence, **changes}, capture, arrival)

    proof = verify()
    assert proof["verified"] and proof["stable_minute"] == (stage in minutes), proof
    assert not verify(source_id=source%3+1)["verified"]
    assert not verify(frames=count-1)["verified"]
    assert not verify(distinct_y_images=count-1)["verified"]
    try:
        verify(source_id=0)
    except ValueError as exc:
        assert "physical sensor" in str(exc)
    else:
        raise AssertionError("synthetic capture accepted as hardware")
    last = root / captures[-1] / "kernel.log"
    for old, new in ((f"sensor={sensor}", "sensor=other"), (f"mode={mode}", "mode=9"),
                     (f"size={size}", "size=1x1"), (f"0x{chip} ", "0xffff "),
                     (f"first_us={arrival[0]}", "first_us=1")):
        last.write_text(sample.replace(old, new))
        assert not verify()["verified"], (stage, old)


def check_report(stage):
    sensor = stage in sources
    minute = stage in minutes
    sample = secure(stage)
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        captures = [f"camera-{time:03d}s" for time in times[stage]]
        manifest = {"venus_probe": True, "venus_stage": stage, "bootargs": f"ufs_write=0 venus_stage={stage}",
                    "openduet": {"storage": "read-only", "ram_load_only": True},
                    "files": {"kernel.macho": {"sha256": "a"*64}}}
        if stage >= 17:
            manifest["venus_sensor"] = sensors[sources[stage]][0]
        proof = {"kernel_sha256": "a"*64, "ufs_write": False, "gpt_matches": True, "captures": captures}
        (root / "kit-manifest.json").write_text(json.dumps(manifest))
        (root / "camera-app-proof.json").write_text(json.dumps(proof))
        for capture in captures:
            (root / capture).mkdir()
            (root / capture / "kernel.log").write_text(sample)
        last = root / captures[1] / "kernel.log"
        if sensor:
            raw = root / "venus.raw"
            data = synthetic_transfer(stage)
            wrong_source = sources[stage]%3 + 1
            for invalid in (None, data[:-1], data+b"x", bytes(len(data)), data[:20]+bytes([wrong_source])+data[21:],
                            data[:16]+bytes(4)+data[20:], data[:24]+bytes(8)+data[32:]):
                if invalid is not None:
                    raw.write_bytes(invalid)
                failed = report(root)
                assert not any(failed[k] for k in ("passed", "encoding_tested", "fps_measured", "stable_minute"))
                assert all(not c["checks"]["transfer"] for c in failed["captures"].values())
            raw.write_bytes(data)
            if stage >= 17:
                for wrong in (None, sensors[wrong_source][0]):
                    changed = dict(manifest, venus_sensor=wrong)
                    if wrong is None:
                        del changed["venus_sensor"]
                    (root / "kit-manifest.json").write_text(json.dumps(changed))
                    try:
                        report(root)
                    except ValueError as exc:
                        assert "wrong Venus sensor" in str(exc)
                    else:
                        raise AssertionError("unexpected sensor accepted")
                (root / "kit-manifest.json").write_text(json.dumps(manifest))
        result = report(root)
        assert result["passed"] and result["encoding_tested"] and result["fps_measured"]
        assert result["stable_minute"] == minute
        assert set(result["captures"]) == {str(time) for time in times[stage]}
        for c in result["captures"].values():
            bench = c["benchmark"]
            assert bench["recording"] == sensor and bench["test_pattern"] != sensor
            assert bench["stable"] == minute and bench["fps"] == 30 and bench["max_gap_ms"] == 37
            assert ("transfer" in c["checks"]) == sensor
        if minute:
            for change in (("minute_ok=1", "minute_ok=0"), ("30000", "29899"),
                           ("30000", "30101"), ("37000", "50001")):
                last.write_text(sample.replace(*change))
                result = report(root)
                assert result["passed"] and result["fps_measured"] and not result["stable_minute"]
        if sensor:
            if minute:
                last.write_text(sample.replace("minute_ok=1", "minute_ok=0") +
                                "\nvenus-pace: samples=1801 peak=430 minute_ok=1\n")
                assert not report(root)["stable_minute"]
            last.write_text(sample.replace("skipped=0", "skipped=1"))
            assert not report(root)["passed"]
            source = sources[stage]
            for other in (0, 1, 2, 3, 4):
                if other == source:
                    continue
                last.write_text(sample.replace(f"source={source}", f"source={other}"))
                failed = report(root)
                checks = failed["captures"][str(times[stage][-1])]["checks"]
                assert not failed["passed"] and not checks["transfer"] and not checks["export"]
            last.write_text(sample.replace(f"venus-bench: bytes={frames[stage]*64}", "venus-bench: bytes=1"))
            assert not report(root)["passed"]
            last.write_text(sample + f"venus-sensor: export={len(data)} source={wrong_source}\n")
            assert not report(root)["passed"]
            if movie:
                check_movie_evidence(root, stage, sample, captures)


for stage in frames:
    check_report(stage)
print("Venus stage evidence: missing, duplicate, reordered and incomplete records rejected")
