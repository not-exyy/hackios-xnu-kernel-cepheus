#!/usr/bin/env python3
"""Replay real accepted FTM5 timings through the host-only DCVS model. No USB."""
import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MODEL = r"""
#define main dcvs_suite_entry
#include "test-dcvs.c"
#undef main
FILTER
int main(void)
{
    const uint64_t event[] = {TIMESTAMPS};
    const struct darwin_touch track[] = {COORDS};
    size_t count = sizeof(event) / sizeof(*event);
    for (unsigned hot = 0; hot <= 1; ++hot) {
        for (unsigned phase = 0; phase < 25000; phase += 1000) {
            runtime();
            v640_touch_boost = v640_native_touch_dcvs = true;
            temperature = hot ? 600 : 450;
            uint64_t t0 = wall + 100000;
            size_t i = 0;
            bool during = false;
            for (wall = t0 - 50000 + phase; wall < t0 + event[count - 1] + 1500000; wall += 25000) {
                while (i < count && t0 + event[i] <= wall) {
                    publish(track[i++], t0);
                }
                assert(v640_dcvs_tick_locked());
                if (wall < t0) assert(core_khz == 257000);
                if (wall >= t0 && wall <= t0 + event[count - 1] && core_khz == 345000)
                    during = true;
            }
            assert(i == count && core_khz == 257000 && !stops);
            assert(hot ? (!during && sends == 2) : (during && sends == 4));
        }
    }
    return 0;
}
"""


BENCH = r"""
#define main bench_suite_entry
#include "test-bench.c"
#undef main
FILTER
int main(void)
{
    const uint64_t event[] = {TIMESTAMPS};
    const struct darwin_touch track[] = {COORDS};
    size_t count = sizeof(event) / sizeof(*event);
    for (unsigned hot = 0; hot <= 1; hot++) {
        for (unsigned phase = 0; phase < 25000; phase += 1000) {
            reset();
            v640_bench_physical = PHYSICAL_ONLY;
            if (!v640_bench_physical) v640_trial.phase = V640_WAIT;
            const unsigned base = v640_bench_physical ? 16 : 32;
            v640_dcvs.seq = base;
            darwin_bench_down = v640_bench_physical ? 0 : 22;
            core_khz = 257000;
            temperature = hot ? 580 : 450;
            uint64_t start = 1000000, end = start + event[count - 1];
            size_t i = 0;
            bool during = false;
            for (clk = start - 50000 + phase; clk < end + 1000000; clk += 25000) {
                while (i < count && start + event[i] <= clk)
                    publish(track[i++], start);
                unsigned prev = v640_dcvs.seq;
                bool keep = v640_bench_tick(clk);
                /* Approximate an extra 17 ms per HFI + GCC measurement. */
                if (prev != v640_dcvs.seq) clk += 17000;
                if (clk < start || hot) assert(core_khz == 257000);
                if (clk >= start && clk <= end && core_khz == 585000)
                    during = true;
                if (!keep) break;
            }
            assert(i == count && core_khz == 257000 && !stopped && !v640_bench_deadline);
            unsigned changes = v640_dcvs.seq - base;
            assert(!(changes & 1) && changes <= 8);
            assert(hot ? (!during && !changes) : (changes >= 2 && (!during || changes == 8)));
            if (!hot) printf("%u %u\n", changes / 2, (unsigned)during);
            if (v640_bench_physical)
                assert(v640_trial.phase == V640_WAIT && v640_trial.gestures == (hot ? 0u : 1u));
        }
    }
    return 0;
}
"""


def motion_filter():
    path = HERE.parents[3] / "references/cepheus-darwin-nabu/drivers/board/input.c"
    data = path.read_text()
    start = data.index("static void\na640_touch_activity(")
    end = data.index("static void\ntouch_post(", start)
    return """
static bool latency_lines(void) { return false; }
static void darwin_tl(const char *format, ...) { (void)format; }
enum { DARWIN_TOUCH_DOWN=1, DARWIN_TOUCH_MOVE, DARWIN_TOUCH_UP };
struct darwin_touch { unsigned type, finger, x, y; uint64_t time; };
static bool PE_parse_boot_argn(const char *arg, uint32_t *val, size_t size) {
    assert(!strcmp(arg,"a640_touch_boost") && size==sizeof(*val));
    *val = 1;
    return true;
}
""" + data[start:end] + """
static void publish(struct darwin_touch t, uint64_t offset) {
    t.time += offset;
    a640_touch_activity(&t);
}
"""


def replay(log, bench=False, physical=False):
    if physical:
        bench = True
    report = runpy.run_path(str(HERE / "check-touch.py"))["summarize"](log)
    if report["rwtouch"] or report["errors"] or not report["fifo_accepted_tracks"]:
        raise ValueError("Expected physical FTM5 packets and confirmed delivery")
    track = max(report["fifo_accepted_tracks"], key=lambda t: t["duration_us"])
    if not 25000 <= track["duration_us"] <= 3000000:
        raise ValueError("Expected a swipe covering at least one 25 ms polling interval")
    start, end = track["down"]["line"], track["up"]["post_line"]
    lines = log.split("\n")[start - 1:end]
    stamps = [int(x) for x in re.findall(r"^tl: p [123] \d+ \d+ \d+ at (\d+)$", "\n".join(lines), re.M)]
    if (len(stamps) != track["posted_events"] or stamps != sorted(stamps)
            or stamps[-1] - stamps[0] != track["duration_us"]):
        raise ValueError("Expected one contiguous, ordered gesture")
    times = ", ".join(str(t - stamps[0]) for t in stamps)
    events = re.findall(r"^tl: p ([123]) (\d+) (\d+) (\d+) at (\d+)$", "\n".join(lines), re.M)
    coords = ", ".join("{%s,%s,%s,%s,%d}" % (k,f,x,y,int(t)-stamps[0]) for k,f,x,y,t in events)
    with tempfile.TemporaryDirectory() as work:
        source, binary = Path(work) / "host.c", Path(work) / "replay"
        template = BENCH.replace("PHYSICAL_ONLY", "true" if physical else "false") if bench else MODEL
        source.write_text(template.replace("TIMESTAMPS", times).replace("COORDS", coords).replace("FILTER", motion_filter()))
        subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pedantic",
                        "-I", str(HERE), str(source), "-o", str(binary)], check=True)
        output = subprocess.check_output([str(binary)], text=True)
    if bench:
        outcomes = [tuple(map(int, x.split())) for x in output.splitlines()]
        if len(outcomes) != 25:
            raise ValueError("Incomplete polling simulation")
        return dict(**({"physical_only_profile": True} if physical else {}),
                    model_only=True, physical_events=len(stamps), duration_us=track["duration_us"],
                    poll_offsets_ms=list(range(25)), idle_ring=True, modeled_vote_ms=17,
                    simulated_45C_585_cycles=sum(n == 4 for n, _ in outcomes),
                    reached_585_before_up=sum(active for _, active in outcomes),
                    simulated_58C_promotions=0, motion_filter=True)
    return dict(model_only=True, physical_events=len(stamps), duration_us=track["duration_us"],
                poll_offsets_ms=list(range(25)), idle_ring=True, simulated_45C_cycles=25,
                simulated_60C_promotions=0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--bench", action="store_true", help="replay the 5-row FTM5 worker")
    parser.add_argument("--physical", action="store_true", help="start the physical-only 5-row worker from cold idle")
    args = parser.parse_args()
    print(json.dumps(replay(args.log.read_text(), args.bench, args.physical), indent=2))
