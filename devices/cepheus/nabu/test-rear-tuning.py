#!/usr/bin/env python3
"""Exercise the actual Mi 9 colour processor with both Semco profiles.

Pass --module-dir DIR to reproduce both files from MIUI .bin sources too.
"""
import argparse
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ISP = HERE.parents[2] / "components/camera/src"
api = runpy.run_path(str(HERE / "rear-tuning.py"))

CHECK = r'''
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include "camera_isp.h"

static void check(const char *path, bool main_sensor) {
    struct isp isp;
    isp_init(&isp);
    assert(isp_load_tuning(&isp, path));
    const struct isp_tuning *t = isp.tuning;
    assert(t->ccm.lights == 3 && t->lsc.lights == (main_sensor ? 3u : 4u) && t->refs == 10);
    for (unsigned i = 0; i < t->refs; i++) {
        assert(t->ref[i][0] > 0 && t->ref[i][1] > 0);
        if (i) assert(t->ref[i][2] < t->ref[i-1][2]);
        isp.wb[0] = 1 / t->ref[i][0];
        isp.wb[2] = 1 / t->ref[i][1];
        assert(fabsf(isp_cct(&isp) - t->ref[i][2]) < 0.1f);
    }

    /* D65 in the no-flash, bright-light cc13_ipe range. The first
     * cc13_bps matrix in these files is identity, not this correction. */
    const float d65[] = {1.7686f, -0.8055f, 0.0369f,
                         main_sensor ? -0.2172f : -0.2202f, 1.5123f,
                         main_sensor ? -0.2951f : -0.2921f, 0.0093f, -0.6578f, 1.6485f};
    assert(fabsf(t->ref[2][0] - (main_sensor ? .493319f : .480635f)) < .000001f);
    assert(fabsf(t->ref[2][1] - (main_sensor ? .642238f : .623670f)) < .000001f);
    isp_tune(&isp, 100, 6500);
    for (int i = 0; i < 9; i++) assert(fabsf(isp.ccm[i/3][i%3] - d65[i]) < .00001f);
    assert(isp.lsc.on);
    /* IMX481's top and bottom Bayer rows are 222 and 1525 in the
     * original grid, so applying full 4:3 corner gains would be wrong. */
    assert(fabsf(isp.lsc.gain[0][0][0] - (main_sensor ? 3.943940f : 4.322961f)) < .00001f);
    assert(fabsf(isp.lsc.gain[0][12][16] - (main_sensor ? 4.038066f : 4.125968f)) < .00001f);
    assert(fabsf(isp.lsc.gain[1][0][0] - (main_sensor ? 3.339070f : 3.405291f)) < .00001f);
    assert(fabsf(isp.lsc.gain[2][0][0] - (main_sensor ? 3.031560f : 3.203133f)) < .00001f);
    /* Check the interpolated colours as well as clamping at either end. */
    for (int lux = 0; lux <= 1000; lux += 20) {
        for (int cct = 1500; cct <= 10500; cct += 250) {
            isp_tune(&isp, lux, cct);
            for (int c = 0; c < 3; c++) {
                const float *row = isp.ccm[c];
                assert(fabsf(row[0] + row[1] + row[2] - 1) < .001f);
                assert(row[c] > 1 && row[c] < 2.5f);
                assert(fabsf(isp.lsc.gain[c][6][8] - 1) < .05f);
                for (int y = 0; y < LSC_H; y++) {
                    for (int x = 0; x < LSC_W; x++) {
                        float gain = isp.lsc.gain[c][y][x];
                        assert(.9f < gain && gain < 5);
                    }
                }
            }
        }
    }
    free(t->file);
    free(isp.tuning);
}
int main(int argc, char **argv) {
    assert(argc == 3);
    check(argv[1], true);
    check(argv[2], false);
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module-dir", type=Path)
    args = parser.parse_args()
    sensors = ("main", "ultrawide")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        if args.module_dir:
            api["prepare"](sensors, args.module_dir, work)
        paths = []
        for sensor in sensors:
            name = api["tuning_name"](sensor)
            original = api["camera_tuning"](sensor)
            if args.module_dir and api["camera_tuning"](sensor, work) != original:
                raise AssertionError(f"Different regenerated tuning for {sensor}")
            paths.append(api["FW"] / name)
            (work / name).write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
            try:
                api["camera_tuning"](sensor, work)
            except ValueError:
                pass
            else:
                raise AssertionError(f"Corrupted tuning was accepted for {sensor}")

        try:
            api["coefficients"](bytes(72), False, "main")
        except ValueError:
            pass
        else:
            raise AssertionError("Invalid colour matrix was accepted")
        source, binary = work / "check.c", work / "check"
        source.write_text(CHECK)
        subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-DHAKIOS_CEPHEUS_REAR", "-DHAKIOS_CEPHEUS_VIDEO", "-I", ISP,
                        source, ISP / "camera_isp.c", "-lm", "-o", binary], check=True)
        subprocess.run([binary, *paths], check=True, cwd=work)
    print("Both Semco profiles passed the camera ISP checks")


if __name__ == "__main__":
    main()
