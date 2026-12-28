#!/usr/bin/env python3
"""Stage the pinned Mi 9 native engine with the Nabu A640 extensions."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import runpy
import tempfile

HERE = Path(__file__).resolve().parent
BOARD = HERE.parents[1]
TOP = BOARD.parents[1]


def replace(data, marker, new):
    if data.count(marker) != 1:
        raise ValueError(f"Native Mi 9 source changed at {marker!r}")
    return data.replace(marker, new)


def add_dcvs(staged):
    """Enable high GX only with the checked Mi 9 PERF, BCM and RX2 profiles."""
    staged["nabu-dcvs.h"] = (HERE / "nabu-dcvs.h").read_text()
    engine = replace(staged["native-engine.h"], "static bool v640_native_gx345;",
                     "static bool v640_native_gx345, v640_interactive, v640_native_dcvs, v640_native_sweep, v640_native_touch_dcvs, v640_touch_boost, v640_native_bw, v640_native_bench, v640_bench_ui_only, v640_bench_physical, v640_bench_long;")
    engine = replace(engine, "if (!v640_native_gx345)", "if (!v640_native_gx345 && !v640_native_dcvs)")
    staged["native-engine.h"] = replace(engine, "perf->gpu[2].khz != 345000",
        "perf->gpu[1].khz != 257000 || perf->gpu[1].vote != 0x00400203 ||\n"
        "\t    perf->gpu[1].acd != UINT32_MAX || perf->gpu[2].khz != 345000")
    engine = replace(staged["native-engine.h"], "v640_native_opp(const struct hfi_perf_table *perf)",
                     "v640_native_opp(const struct hfi_perf_table *perf, const struct a640_arc_rail *rails)")
    staged["native-engine.h"] = replace(engine, "\tif (perf->gpu_levels != 6 ||", r"""	if (v640_native_sweep || v640_native_bw) {
		/* These are the common SM8150 v2 entries in both cepheus speed bins.
		 * Require matching live GFX/MX corners and the measured RX2 floors. */
		static const uint32_t khz[] = { 0, 257000, 345000, 427000, 499200, 585000 };
		static const uint32_t vote[] = { 0, 0x00400203, 0x00800204, 0x00c00305, 0x00e00406, 0x01000407 };
		if (perf->gpu_levels != 6 || rails[A640_ARC_CX].count <= 6 ||
		    rails[A640_ARC_CX].levels[6] != 384 || rails[A640_ARC_MX].count <= 4 ||
		    rails[A640_ARC_MX].levels[2] != 128 || rails[A640_ARC_MX].levels[3] != 192 ||
		    rails[A640_ARC_MX].levels[4] != 256)
			return false;
		for (unsigned i = 0; i < 6; ++i)
			if (perf->gpu[i].khz != khz[i] || perf->gpu[i].vote != vote[i] ||
			    perf->gpu[i].acd != UINT32_MAX)
				return false;
		printf("nabu-perf: verified cepheus GX 257000 345000 427000 499200 585000 kHz CX=6 MX=4\n");
	}
	if (perf->gpu_levels != 6 ||""")
    sequence = replace(staged["native-sequence.h"], "v640_native_opp(perf)", "v640_native_opp(perf, rails)")
    for name in ("nabu-interactive-profile.h", "nabu-interactive.h", "nabu-bw-table.h", "nabu-blit-load.h", "nabu-bw-runtime.h", "nabu-soak.h", "nabu-bench.h"):
        staged[name] = (HERE / name).read_text()
    sequence = replace(sequence, "static bool\nv640_boot_cmd_db(",
        '#include "nabu-bw-table.h"\n\nstatic bool\nv640_boot_cmd_db(')
    sequence = replace(sequence, "\treturn true;\n}\n\nstatic bool\nv640_boot_power_tables(",
        "\treturn !v640_native_bw || v640_bw_prepare(db, size, bw);\n}\n\nstatic bool\nv640_boot_power_tables(")
    sequence = replace(sequence, "\t\tr->gmu_bw.msg_write = reply.msg_write;", r"""		r->gmu_bw.msg_write = reply.msg_write;
		if (v640_native_bw) {
			if (r->gmu_bw.phase != 2 || reply.ack != 0x00110303 || reply.echo != 0x0020a003 ||
			    reply.verdict || !v640_boot_match(r, &rpmh_on, 1))
				goto stop;
			v640_bw_accepted = true;
			printf("nabu-bw: table levels=%u ack=%#x echo=%#x verdict=%u rpmh=%#x\n",
			    bw.levels, reply.ack, reply.echo, reply.verdict, v640_worker.items[0].value);
		}""")
    sequence = replace(sequence, "\t\tv640_cp_trial(r, cb);", r"""		v640_cp_trial(r, cb);
		if (v640_native_bw && !v640_interactive && !v640_bw_load(r, cb)) {
			v640_blit_verified = false;
			printf("nabu-bw: load failed, retaining DMA and OOB for cold reset\n");
			darwin_loader_request_stop();
			return;
		}""")
    sequence = replace(sequence, "static void\nv640_gx_trial(",
                       '#define V640_INTERACTIVE 1\n#define V640_BENCH 1\n#include "nabu-dcvs.h"\n#include "nabu-blit-load.h"\n#include "nabu-bw-runtime.h"\n'
                       '#include "nabu-soak.h"\n#include "nabu-bench.h"\n\nstatic void\nv640_gx_trial(')
    sequence = replace(sequence, "v640_native_gx345 ? 2u : 1u, 0xff };",
                       "v640_native_gx345 ? 2u : 1u, v640_interactive ? v640_bw_row[1] : 0xff };")
    sequence = replace(sequence, "static const uint32_t slumber[] = { 0x00700321,",
                       "const uint32_t slumber[] = { v640_native_sweep ? 0x00f00321 : (v640_native_dcvs && !v640_interactive ? 0x00900321 : 0x00700321),")
    sequence = replace(sequence, "v640_native_gx345 && words[0] == 0x0050041e",
                       "(v640_native_gx345 || v640_native_dcvs) && (words[0] & 0xfffff) == 0x41e")
    sequence = replace(sequence, "(v640_native_gx345 && reply.ack != 0x00010304)",
                       "((v640_native_gx345 || v640_native_dcvs) && reply.ack != 0x00010304)")
    sequence = replace(sequence, "if (v640_native_gx345 && (r->gpu_gx.ack[2]",
                       "if ((v640_native_gx345 || v640_native_dcvs) && (r->gpu_gx.ack[2]")
    staged["native-sequence.h"] = replace(sequence, "\tr->gpu_gx.rbbm = v640_worker.items[0].value;", r'''
	if (!v640_dcvs_probe(r, cb, m)) {
		printf("nabu-dcvs: probe failed, retaining DMA and OOB until cold reset\n");
		darwin_loader_request_stop();
		return;
	}
	/* HFI and power checks use the same scratch array as the register read. */
	if (v640_native_dcvs && !v640_boot_read(r, rbbm, V640_ARRAY_COUNT(rbbm)))
		return;
	r->gpu_gx.rbbm = v640_worker.items[0].value;''')
    runtime = replace(staged["native-runtime.h"], "    gpu_kept = true;",
        "    if (v640_native_dcvs) {\n"
        "        v640_dcvs.window = now_us();\n"
        "        v640_dcvs.ready = true;\n"
        "    }\n    gpu_kept = true;")
    staged["native-runtime.h"] = runtime
    owner = replace(staged["native-owner.h"], "static bool a640_native_renewing;", r'''static bool a640_native_renewing;
/* Last RX2 renewal, in now_us() units: start of the request (RPMh lock held)
 * and its reply. Read by the private long replay to align gestures. */
volatile uint64_t darwin_native_renew_us;
volatile uint64_t darwin_native_renew_done_us;

static bool
v640_dcvs_lease_ok(void)
{
    volatile struct a640_gpu_lease *p = a640_native_lease;
    return p && p->features == (v640_interactive ? A640_LEASE_RENEWABLE : 0u) && p->generation == a640_native_generation &&
        p->reply_generation == a640_native_generation && p->reply == a640_native_sequence &&
        p->request == p->reply && !p->result && !p->blocked && p->held == 1 &&
        p->cx == 6 && p->mx == 4 && p->outcome_cx == 5 && p->outcome_mx == 5;
}''')
    owner = replace(owner, "static bool a640_native_renewing;",
                    'static bool a640_native_renewing;\n\n#include "nabu-interactive-profile.h"')
    owner = replace(owner, "    const uint32_t sequence = ++a640_native_sequence;",
        "    const uint64_t started = operation == A640_LEASE_RENEW ? now_us() : 0;\n"
        "    const uint32_t sequence = ++a640_native_sequence;")
    owner = replace(owner,
        "                operation, p->result, p->held, p->cx, p->mx, p->blocked, p->reply_generation);",
        "                operation, p->result, p->held, p->cx, p->mx, p->blocked, p->reply_generation);\n"
        "            if (operation == A640_LEASE_RENEW) {\n"
        "                const uint64_t done = now_us();\n"
        "                __atomic_store_n(&darwin_native_renew_us, started, __ATOMIC_RELEASE);\n"
        "                __atomic_store_n(&darwin_native_renew_done_us, done, __ATOMIC_RELEASE);\n"
        "                printf(\"nabu-lease: renew at=%llu done=%llu\\n\", started, done);\n"
        "            }")
    owner = replace(owner, "a640_native_request(A640_LEASE_RENEW);",
                    "a640_native_request(A640_LEASE_RENEW) && (!v640_interactive || v640_dcvs_lease_ok());")
    owner = replace(owner, "uint32_t touch, uint32_t renew, uint32_t features)",
                    "uint32_t touch, uint32_t renew, uint32_t features, bool with_ftm5)")
    owner = replace(owner, "return mode == 7 && !touch && !renew", r"""if (with_ftm5) {
        uint32_t probe = 0, boost = 0, pre = 0, haptic = 1, cpu = 1, ddr = 1;
        if (touch != 1 || !PE_parse_boot_argn("ftm5_probe", &probe, sizeof(probe)) || probe != 2 ||
            !PE_parse_boot_argn("ftm5_boost", &boost, sizeof(boost)) || boost != 1 ||
            !PE_parse_boot_argn("ftm5_pre_power", &pre, sizeof(pre)) || pre != 1 ||
            !PE_parse_boot_argn("haptic", &haptic, sizeof(haptic)) || haptic ||
            !PE_parse_boot_argn("cpufreq", &cpu, sizeof(cpu)) || cpu ||
            !PE_parse_boot_argn("ddr", &ddr, sizeof(ddr)) || ddr)
            return false;
    } else if (touch) {
        return false;
    }
    return mode == 7 && !renew""")
    owner = replace(owner, "    if (gx != 257) {\n        if (gx != 345 ||",
        r"""    uint32_t dcvs = 0, hwcg = 0, osm = 0, buttons = 0, sweep = 0, touch_boost = 0, bw = 0, bench = 0, ui_only = 0, physical = 0, soak = 0;
    PE_parse_boot_argn("a640_soak", &soak, sizeof(soak));
    PE_parse_boot_argn("a640_physical", &physical, sizeof(physical));
    PE_parse_boot_argn("a640_ui_only", &ui_only, sizeof(ui_only));
    PE_parse_boot_argn("a640_bench", &bench, sizeof(bench));
    PE_parse_boot_argn("a640_bw", &bw, sizeof(bw));
    PE_parse_boot_argn("a640_dcvs", &dcvs, sizeof(dcvs));
    PE_parse_boot_argn("a640_touch_boost", &touch_boost, sizeof(touch_boost));
    PE_parse_boot_argn("a640_sweep", &sweep, sizeof(sweep));
    PE_parse_boot_argn("a640_nabu", &hwcg, sizeof(hwcg));
    PE_parse_boot_argn("osm_ui", &osm, sizeof(osm));
    PE_parse_boot_argn("buttons", &buttons, sizeof(buttons));
    uint32_t interactive = 0;
    PE_parse_boot_argn("a640_interactive", &interactive, sizeof(interactive));
    if (interactive) {
        if (interactive != 1 || gx != 257 || hwcg || dcvs || sweep || touch_boost != 1 ||
            bw || bench || ui_only || physical || soak || !v640_ui_allowed(mode, touch, p->features)) {
            printf("nabu-interactive: unsafe profile refused\n");
            darwin_loader_request_stop();
            return;
        }
        v640_interactive = v640_native_bw = v640_native_dcvs = true;
        v640_native_touch_dcvs = v640_touch_boost = true;
    } else if (gx != 257 || dcvs || sweep || touch_boost || bw || bench || ui_only || physical || soak) {
        uint32_t cpu = 1, mem = 1, haptic = 1;
        uint32_t trace = 0;
        if ((soak && (soak != 180 || bench != 1 || physical || ui_only)) ||
            (physical && (physical != 1 || bench != 1 || ui_only)) ||
            (ui_only && (ui_only != 1 || bench != 1)) ||
            (bench && (bench != 1 || bw != 1 || dcvs != 2 || touch != 1 || touch_boost != 1 ||
                !PE_parse_boot_argn("touch_lat", &trace, sizeof(trace)) || trace != 1)) ||
            (bw && (bw != 1 || sweep || (!bench && (dcvs != 1 || touch_boost || touch)) ||
                !PE_parse_boot_argn("cpufreq", &cpu, sizeof(cpu)) || cpu ||
                !PE_parse_boot_argn("ddr", &mem, sizeof(mem)) || mem ||
                !PE_parse_boot_argn("haptic", &haptic, sizeof(haptic)) || haptic)) ||
            (touch_boost && (dcvs != 2 || touch_boost != 1 || sweep)) ||
            (sweep && (sweep != 5 || !dcvs)) ||
            (dcvs ? (dcvs > 2 || gx != 257 || hwcg || osm || buttons) : gx != 345) ||""")
    owner = replace(owner, "a640_gx_bounded(mode, touch, renew, p->features)",
                    "a640_gx_bounded(mode, touch, renew, p->features, dcvs == 2)")
    owner = replace(owner, "        v640_native_gx345 = true;",
                    "        v640_bench_long = soak == 180;\n        v640_bench_physical = physical == 1;\n        v640_bench_ui_only = ui_only == 1;\n        v640_native_bench = bench == 1;\n        v640_native_bw = bw == 1;\n        v640_native_dcvs = dcvs == 1 || dcvs == 2;\n"
                    "        v640_touch_boost = touch_boost == 1;\n        v640_native_touch_dcvs = dcvs == 2;\n"
                    "        v640_native_sweep = sweep == 5;\n        v640_native_gx345 = gx == 345;")
    owner = owner.replace("touch || v640_native_gx345", "touch || v640_native_gx345 || v640_native_dcvs")
    if owner.count("if (v640_native_gx345 && (p->cx") != 2:
        raise ValueError("Expected both RX2 checks")
    owner = owner.replace("if (v640_native_gx345 && (p->cx", "if ((v640_native_gx345 || v640_native_dcvs) && (p->cx")
    staged["native-owner.h"] = replace(owner, "        if (a640_native_renewing && !a640_native_start_renewal()) {",
        r'''        if (v640_native_dcvs && !v640_dcvs_start()) {
            printf("nabu-dcvs: worker unavailable, stopping\n");
            darwin_loader_request_stop();
        }
        if (a640_native_renewing && !a640_native_start_renewal()) {''')


def native_sources(firmware):
    """Regenerate the original 15 inputs without a private OpenDuet kit."""
    engine = BOARD / "a640"
    pins = json.loads((HERE / "native-sha256.json").read_text())
    if len(pins) != 15:
        raise ValueError("Incomplete native engine manifest")
    if not firmware.is_dir():
        raise FileNotFoundError("Set CEPHEUS_GPU_FIRMWARE to a directory of local Mi 9 GPU firmware")
    with tempfile.TemporaryDirectory(prefix="cepheus-native-") as directory:
        generated = Path(directory)
        runpy.run_path(str(engine / "prepare-native-engine.py"))["prepare"](generated, firmware)
        staged = {}
        for name, digest in pins.items():
            source = engine if name in ("gpu-lease.h", "native-owner.h", "native-runtime.h") else generated
            data = (source / name).read_text()
            # Preserve the names and banner used for the hardware-tested Darwin build.
            data = (data.replace("hakios_", "darwin_").replace("HAKIOS_", "DARWIN_")
                    .replace("HakiosGPU", "DarwinGPU").replace("HakiOS", "Darwin")
                    .replace("hakios.adreno.c", "darwin.adreno.c")
                    .replace("Generated from devices/cepheus/a640", "Generated from cepheus/a640"))
            if hashlib.sha256(data.encode()).hexdigest() != digest:
                raise ValueError(f"Native source differs from the Mi 9 reference: {name}")
            staged[name] = data
    return staged


def stage(dest, common=False, firmware=None):
    if firmware is None:
        firmware = Path(os.environ.get("CEPHEUS_GPU_FIRMWARE", TOP / "build/cepheus-a640-stock/firmware"))
    staged = native_sources(firmware)
    engine = replace(staged["native-engine.h"], '#include "native-sequence.h"',
                     '#include "nabu-a640.h"\n#include "native-sequence.h"')
    staged["native-engine.h"] = replace(engine, 'if (!adreno640_inspect_firmware() ||',
        'if (!v640_sqe_valid((const uint8_t *)v640_cp_sqe, sizeof(v640_cp_sqe),\n'
        '\t    sizeof(((struct v640_cp_memory *)0)->sqe)) || !adreno640_inspect_firmware() ||')
    staged["native-sequence.h"] = replace(staged["native-sequence.h"],
        'if (!v640_cp_configure(r) || !v640_gx_notify(r, V640_CP_SQE_CNTL, 1))',
        'if (!v640_cp_configure(r) || !v640_nabu_core(v640_native_mode) ||\n'
        '\t    !v640_gx_notify(r, V640_CP_SQE_CNTL, 1))')
    staged["nabu-a640.h"] = (HERE / "nabu-a640.h").read_text()
    add_dcvs(staged)
    dest.mkdir(parents=True, exist_ok=True)
    for name, text in staged.items():
        path = dest / name
        if common:
            text = text.replace("darwin_", "hakios_").replace("DARWIN_", "HAKIOS_").replace("DarwinGPU", "HakiosGPU")
        if path.is_symlink():
            raise ValueError(f"Unexpected symlink {path}")
        if not path.exists() or path.read_text() != text:
            path.write_text(text)
    print(f"{dest}: {len(staged)} native files")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--common", action="store_true", help="use the hakios_ symbol prefix")
    parser.add_argument("--firmware", type=Path, help="directory containing local stock GPU firmware")
    args = parser.parse_args()
    stage(args.destination, args.common, args.firmware)

