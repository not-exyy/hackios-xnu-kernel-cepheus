"""Compile each tree's actual patched gpu_times() with in-memory CP scratch data."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
src = Path("drivers/board/adreno.c")
# Model only the DCVS inputs to gpu_times(). No HFI, GPU or clock accesses.
hooks = """
static bool v640_native_dcvs, v640_native_bw, v640_bw_accepted;
static bool v640_bw_running(void) { return v640_native_bw && v640_bw_accepted; }
static bool v640_dcvs_running(void) { return v640_native_dcvs; }
static void v640_dcvs_cost(uint64_t a, uint64_t b) { (void)a; (void)b; }
"""
transitions = """
    /* The dynamic profile advertises the 257 MHz boot row throughout. */
    assert(mi9.speed_count == 2 && mi9.default_speed == 1);
    const unsigned before = reports;
    core_khz = 345000;
    sample(span, 2 * span);
    assert(reports == before && !a640_cp_load.last); /* fixed boot profile */
    v640_native_dcvs = true;
    core_khz = 257000;
    sample(2 * span, 2 * span + span / 2);
    core_khz = 345000;
    sample(3 * span, 3 * span + 19200);
    assert(reports == before && a640_cp_load.busy == 19200);
    sample(4 * span - 19200, 4 * span);
    assert(reports == before + 1 && khz == 345000 && elapsed == 100000);
    assert(busy == 2 && peak == 1000 && a640_cp_load.down_windows == 1);
    sample(4 * span, 4 * span + span / 2);
    core_khz = 257000;
    sample(5 * span, 5 * span + 19200);
    assert(reports == before + 1 && !a640_cp_load.down_windows);
    sample(6 * span - 19200, 6 * span);
    assert(reports == before + 2 && khz == 257000 && elapsed == 100000);
    assert(busy == 2 && peak == 1000 && hint == 257000);
    core_khz = 427000;
    sample(6 * span, 7 * span);
    assert(reports == before + 2 && !a640_cp_load.last);
    core_khz = 345000;
    sample(7 * span, 7 * span + 123);
    sample(64 * span, 64 * span + 19200);
    assert(reports == before + 2 && a640_cp_load.busy == 19200);
    /* Neither the boot sweep nor a BW request without an ACK enables high rows. */
    const uint32_t high[] = {427000, 499200, 585000};
    uint64_t at = 65 * span;
    for (unsigned flags = 0; flags < 7; ++flags) {
        v640_native_dcvs = (flags & 1) != 0;
        v640_native_bw = (flags & 2) != 0;
        v640_bw_accepted = (flags & 4) != 0;
        for (unsigned i = 0; i < 3; ++i) {
            core_khz = high[i];
            sample(at, at + span);
            at += span;
            assert(reports == before + 2 && !a640_cp_load.last);
        }
    }
    v640_native_dcvs = v640_native_bw = v640_bw_accepted = true;
    const uint32_t sweep[] = {257000, 345000, 427000, 499200, 585000, 499200, 427000, 345000, 257000};
    for (unsigned i = 0; i < sizeof(sweep) / sizeof(sweep[0]); ++i) {
        core_khz = sweep[i];
        sample(at, at + 19200);
        assert(a640_cp_load.busy == 19200 && !a640_cp_load.down_windows);
        sample(at + span - 19200, at + span);
        assert(reports == before + 3 + i && khz == sweep[i] && hint == khz);
        assert(elapsed == 100000 && peak == 1000 && busy == 2);
        sample(at + span, at + span + span / 2);
        at += 2 * span;
    }
    const uint32_t invalid[] = {0, 426999, 427001, 499000, 499199, 499201, 584999, 585001, 675000};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        core_khz = invalid[i];
        sample(at, at + span);
        at += span;
        assert(reports == before + 11 && !a640_cp_load.last);
    }
    core_khz = 585000;
    sample(at, at + 19200);
    v640_bw_accepted = false;
    sample(at + span - 19200, at + span);
    assert(reports == before + 11 && !a640_cp_load.last);

"""

if len(sys.argv) != 3:
    raise SystemExit("test.py COMMON_TREE DARWIN_TREE")
for flavour, root in zip(("common", "darwin"), sys.argv[1:]):
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        (work / src).parent.mkdir(parents=True)
        shutil.copyfile(Path(root) / src, work / src)
        for marker, prefix in (("a640_cp_observe(", ""), ("a640_queue_mark(", "queue-"),
                               ("v640_bw_running(", "dcvs-")):
            if marker not in (work / src).read_text():
                patch = (here / (prefix + flavour + ".patch")).read_bytes()
                # Only adreno.c is in the host harness, not the IOKit service.
                patch = patch.split(b"--- a/drivers/iokit/BoardGPU.cpp")[0]
                subprocess.run(["patch", "-s", "-f", "-F0", "-p1"], cwd=work, check=True, input=patch)
        text = (work / src).read_text()
        assert "a640_queue_mark(gpu_fence);\n\tring_send();" in text
        start = text.index("/*\n * Adapted 2026-12-24 for cepheus from hxfuxyy/iPadOS-nabu")
        end = text.index("\n}", text.index("\ngpu_times(void)", start)) + 2
        cc = shlex.split(os.environ.get("CC", "cc"))
        for native in (False, True):
            test = (here / "test.c.in").read_text()
            if native:
                (work / "a640-native").mkdir()
                (work / "a640-native/native-engine.h").touch()
                test = test.replace("    return 0;\n}", transitions + "    return 0;\n}")
                assert transitions in test
            test = test.replace("/* DRIVER */", (hooks if native else "") + text[start:end])
            (work / "test.c").write_text(test)
            subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                                 "test.c", "-o", "test"], cwd=work, check=True)
            subprocess.run([work / "test"], cwd=work, check=True)
        print(flavour, "CP timing tests passed with and without native DCVS")
