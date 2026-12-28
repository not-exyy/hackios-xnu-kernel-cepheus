#!/usr/bin/env python3
"""Compile the cepheus AF functions on the host against mock CCI and TLMM.

Pass the prepared kernel tree or its camera.c to check an integrated build.
With no arguments, apply rear-power and rear-focus to the pinned front driver
in memory. All intermediate files are written to a temporary directory.
"""
import argparse
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
REFERENCE = HERE.parents[2] / "references/cepheus-darwin-nabu"


def check_stock():
    """Verify the mock's bus contract using the pinned MIUI actuatorDriver records."""
    modes = runpy.run_path(str(HERE / "rear-modes.py"))
    for sensor, spec in modes["SENSORS"].items():
        path = modes["FW"] / f"com.qti.sensormodule.semco_{spec.chip}.bin"
        data = modes["checked"](path, spec.module_sha256)
        # The pinned reader runs its main() unconditionally. '-' lists the
        # sensor without creating a table or modifying the input module.
        reader = str(modes["CONVERTER"])
        with patch.object(sys, "argv", [reader, str(path), "-"]), redirect_stdout(StringIO()):
            module = runpy.run_path(reader)["Module"](data)
        sid, = [s for s in module.order if module.syms[s][0] == "actuatorDriver"]
        record = module.words(sid)
        main = sensor == "main"
        name = "cepheus_imx586_lc898217xc_semco" if main else "cepheus_imx481_ak7374_semco"
        assert module.value(record[4]).rstrip(b"\0") == name.encode()
        assert record[5:9] == (0xe4 if main else 0x18, 1, 2, 10)
        assert module.power(*record[9:11]) == [(4, 1, 5 if main else 10)]
        assert module.power(*record[11:13]) == [(4, 0, 0 if main else 1)]
        assert record[13] == 1
        assert module.words(record[14]) == (1, 2, 0x84 if main else 0, 0, 1, 0, 0, 0, 0 if main else 6)
        init = [(0xb3, 0, 1, 1, 4, 10)] if main else [
            (0, 0x3c, 1, 1, 0, 100), (1, 0, 1, 1, 0, 100), (2, 0, 1, 1, 0, 100)]
        assert record[15] == len(init) and module.regsetting(record[16]) == init
        assert record[17] == 0 and not module.value(record[18])
        print(f"Verified {name} actuator data")


def harness(driver):
    api = runpy.run_path(str(HERE / "rear-focus.py"))
    text = driver.read_text()
    if "cepheus_main(void)" not in text:
        text = runpy.run_path(str(HERE / "rear-power.py"))["apply"](text)
    if "cepheus_af_start(void)" not in text:
        text = api["apply"](text)
    try:
        api["apply"](text)
    except ValueError:
        pass
    else:
        raise AssertionError("duplicate patch was accepted")

    def extract(start, end):
        i = text.index(start)
        return text[i:text.index(end, i)]

    session = extract("static bool\ndarwin_start(void)", "static bool darwin_started;")
    if not session.index("read_chip_id()") < session.index("cepheus_af_start()") < session.index('sensor_table("on")'):
        raise AssertionError("AF start must follow sensor identification and precede stream-on")
    for part in ("EEPROM", "POWER", "FOCUS"):
        if text.count(api[part]) != 1:
            raise AssertionError(f"Unexpected {part} code in {driver}")
    return "".join((
        MOCK,
        extract("static bool\ncepheus_front(void)", "/* The pins written"),
        extract("static uint32_t found_supply_cfg", "static unsigned\nsupply_gpio("),
        extract("static const char *\ncepheus_gate_name(void)", "/* A GPIO-switched supply"),
        BUS,
        extract("/* Semco V12.", "/*\n * While powered up"),
        api["POWER"], api["FOCUS"],
        TEST,
    ))


MOCK = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#define DARWIN_CAMERA_NO_FOCUS UINT32_MAX
#define PPID_BOB 0x5a0
#define SOURCE_SENSOR 0
#define _DARWIN_BOARD_H
#define TLMM_WHOLE_CONTROLLER
#define DARWIN_TLMM 0
static unsigned offsets[160] = {[24] = 0x518000, [95] = 0x95f000, [132] = 0xd84000};
struct {
    struct {
        unsigned *offsets;
    } pins;
} board = {{offsets}};
#define darwin_board() (&board)
static unsigned expected, dry, waits, ntrans, fail, nwrite, write_count, mode, start, end, wrong;
static bool stopping, fault, drop, bob, healthy_ok;
static unsigned cfg, io;
static uint32_t rd(uintptr_t addr) {
    if (addr == 0xd84004) return 3;
    assert(addr == expected || addr == expected + 4);
    return addr == expected ? cfg : io;
}
static void wr(uintptr_t addr, uint32_t value) {
    assert(!dry && (addr == expected || addr == expected + 4));
    ++write_count;
    if (addr == expected)
        cfg = value;
    else if (value)
        io = fault ? 2 : 3;
    else if (!drop)
        io = 0;
}
#include "tlmm.h"
static bool powered, broken, leaving, darwin_open, darwin_switch_to;
static unsigned darwin_source;
static uint32_t af_position;
static struct {
    const char *chip, *name;
    struct {
        unsigned ramp_us;
    } vio;
} sensor, *hw = &sensor;
static struct {
    unsigned id, id_mask, id_address, address_bytes, data_bytes;
} table, *ctab = &table;
struct bus {
    struct {
        unsigned sda, scl;
    } pins;
};
static struct bus cci_bus;
static bool sm8150(void) { return true; }
static void say(const char *fmt, ...) { (void)fmt; }
static unsigned sensor_address(void) { return 0x1a; }
static void wait_ms(unsigned ms) { waits += ms * 1000; }
static void spin_us(unsigned us) { waits += us; }
static bool healthy(void) { return healthy_ok; }
static bool cepheus_regulated(unsigned ppid, bool report) {
    (void)report;
    assert(ppid == PPID_BOB);
    return bob;
}
static bool session_stopping(void) { return stopping; }
static void give_up(const char *why) {
    (void)why;
    broken = true;
}
static bool PE_parse_boot_argn(const char *key, uint32_t *out, unsigned len) {
    assert(!strcmp(key, "cam_rear_af") && len == 4);
    *out = mode;
    return mode != 0;
}
'''

BUS = r'''
static unsigned last_dac, polls, busy, ncal;
static bool absent, cancel, lose_bob;
static bool i2c_transfer(struct bus *bus, uint8_t addr, const uint8_t *out, unsigned n, uint8_t *in,
                         unsigned count) {
    bool main = cepheus_main();
    assert(bus == &cci_bus);
    if (addr == 0x1a) {
        assert(count == 2 && n == 2 && out[0] == 0 && out[1] == 0x16);
        in[0] = ctab->id >> 8;
        in[1] = (uint8_t)ctab->id ^ (wrong == 8);
        return true;
    }
    ++ntrans;
    if (fail == ntrans) return false;
    if (addr == 0x51) {
        assert(n == 2 && out[0] == 0 && in && !write_count && waits >= 10000);
        unsigned w = ncal++ % 4;
        if (w == 0) {
            assert(count == 1 && out[1] == 1);
            *in = wrong == 1 ? 4 : 3;
        }
        if (w == 1) {
            assert(count == 1 && out[1] == 13);
            *in = wrong == 2 ? 7 : 40;
        }
        if (w >= 2) {
            assert(count == 2 && out[1] == (w == 2 ? (main ? 0x54 : 0x5a) : (main ? 0x60 : 0x52)));
            unsigned v = w == 2 ? end : start;
            in[0] = (v >> 8);
            in[1] = v ^ (wrong == 3 && ncal == 8);
        }
        return true;
    }
    assert(io == 3 && !dry && cfg == CFG_OUTPUT);
    assert(waits >= (main ? 15135u : 20135u));
    assert(addr == (main ? 0x72 : 0x0c));
    if (count) {
        assert(main && count == 1 && n == 1 && out[0] == 0xb3);
        assert(waits >= 15135 + polls * 1000);
        if (absent) return false;
        if (cancel) stopping = true;
        if (lose_bob) bob = false;
        *in = (++polls <= busy);
        return true;
    }
    assert(!in && !stopping && bob);
    if (main) assert(polls > busy);
    if (!main && nwrite < 3) {
        assert(n == 2 && out[0] == nwrite && out[1] == (nwrite ? 0 : 0x3c));
        ++nwrite;
        return true;
    }
    assert(n == 3 && out[0] == (main ? 0x84 : 0));
    unsigned v = (out[1] << 8) | out[2];
    if (!main) assert(!(v & 63));
    last_dac = main ? v : v >> 6;
    assert(last_dac >= start && last_dac <= end);
    ++nwrite;
    return true;
}
'''

TEST = r'''
static void reset(bool main) {
    hw->chip = main ? "IMX586" : "IMX481";
    cci_bus.pins.sda = main ? 19 : 17;
    cci_bus.pins.scl = cci_bus.pins.sda + 1;
    ctab->id = main ? 0x586 : 0x481;
    ctab->address_bytes = 2;
    ctab->data_bytes = 2;
    ctab->id_address = 0x16;
    ctab->id_mask = 65535;
    hw->name = hw->chip;
    powered = darwin_open = healthy_ok = bob = supply_gpio_switched[2] = true;
    broken = leaving = stopping = fault = darwin_switch_to = drop = false;
    darwin_source = SOURCE_SENSOR;
    af_position = DARWIN_CAMERA_NO_FOCUS;
    mode = 2;
    /* Sample infinity and macro endpoints from the two Mi 9 modules. */
    start = main ? 293 : 395;
    end = main ? 872 : 846;
    absent = cancel = lose_bob = false;
    cfg = 3;
    io = 0;
    expected = main ? 0x518000 : 0x95f000;
    waits = polls = busy = nwrite = write_count = ntrans = fail = wrong = dry = ncal = 0;
    assert(!cepheus_vaf_pin && !supply_gpio_switched[3]);
}
static void idle(void) {
    assert(!cepheus_vaf_pin && !supply_gpio_switched[3] && !io && cfg == 3);
    assert(af_position == DARWIN_CAMERA_NO_FOCUS);
}
static void test(bool main) {
    reset(main);
    dry = 1;
    mode = 0;
    assert(read_chip_id());
    cepheus_af_start();
    assert(!ntrans && !write_count);
    idle();
    reset(main);
    dry = 1;
    mode = 1;
    assert(read_chip_id());
    cepheus_af_start();
    assert(ntrans == 8 && !write_count);
    idle();
    reset(main);
    dry = 1;
    wrong = 8;
    mode = 1;
    assert(!read_chip_id());
    assert(!ntrans);
    /* Reject invalid sessions before even the first EEPROM transaction. */
#define CHECK_REJECT(condition, no_reads) \
    do { \
        reset(main); \
        dry = 1; \
        condition; \
        cepheus_af_start(); \
        assert(!write_count && !nwrite && !cepheus_vaf_pin); \
        if (no_reads) assert(!ntrans); \
    } while (0)
    CHECK_REJECT(mode = 0, true);
    CHECK_REJECT(mode = 3, true);
    CHECK_REJECT(hw->chip = "S5K3T1", true);
    CHECK_REJECT(cci_bus.pins.sda++, true);
    CHECK_REJECT(ctab->id = 1, true);
    CHECK_REJECT(powered = false, true);
    CHECK_REJECT(stopping = true, true);
    CHECK_REJECT(darwin_switch_to = true, true);
    CHECK_REJECT(darwin_open = false, true);
    CHECK_REJECT(darwin_source = 1, true);
    CHECK_REJECT(broken = true, true);
    CHECK_REJECT(leaving = true, true);
    CHECK_REJECT(supply_gpio_switched[2] = false, true);
    /* Wrong vendor, product, inconsistent DAC pair, or invalid limits. */
    CHECK_REJECT(wrong = 1, false);
    CHECK_REJECT(wrong = 2, false);
    CHECK_REJECT(wrong = 3, false);
    CHECK_REJECT(start = 0, false);
    CHECK_REJECT(start = end, false);
    CHECK_REJECT(start = end + 1, false);
    CHECK_REJECT(end = 1023, false);
    CHECK_REJECT(bob = false, false);
    CHECK_REJECT(healthy_ok = false, false);
    CHECK_REJECT(cfg |= CFG_FUNCTION(1), false);
    CHECK_REJECT(cfg |= CFG_EGPIO_PRESENT, false);
    CHECK_REJECT(io = 3, false);
#undef CHECK_REJECT
    /* No retry of a write or an EEPROM transaction. Only the read-only
     * LC898217XC startup poll may retry after a transient bus failure. */
    for (unsigned i = 1; i <= (main ? 10u : 12u); i++) {
        reset(main);
        fail = i;
        cepheus_af_start();
        if (main && i == 9) {
            assert(ntrans == 11 && nwrite == 1 && polls == 1 && last_dac == start);
            cepheus_af_down();
        }
        idle();
    }
    reset(main);
    fault = true;
    cepheus_af_start();
    idle();
    if (main) {
        reset(main);
        busy = 24;
        cepheus_af_start();
        assert(polls == 25 && nwrite == 1 && last_dac == start);
        cepheus_af_down();
        idle();
        reset(main);
        busy = 25;
        cepheus_af_start();
        assert(polls == 25 && !nwrite);
        idle();
        reset(main);
        absent = true;
        cepheus_af_start();
        assert(!polls && !nwrite && ntrans == 33);
        idle();
        reset(main);
        cancel = true;
        busy = 1;
        cepheus_af_start();
        assert(polls == 1 && !nwrite);
        idle();
        reset(main);
        lose_bob = true;
        cepheus_af_start();
        assert(polls == 1 && !nwrite);
        idle();
    }
    reset(main);
    busy = 9;
    assert(read_chip_id() && !ntrans);
    cepheus_af_start();
    assert(af_position == 768 && last_dac == start && nwrite == (main ? 1u : 4u));
    unsigned count = nwrite;
    cepheus_af_move(0);
    cepheus_af_move(769);
    cepheus_af_move(16);
    assert(nwrite == count);
    for (unsigned i = 720; i >= 48; i -= 48)
        cepheus_af_move(i);
    cepheus_af_move(16);
    assert(last_dac == end && af_position == 16);
    unsigned before = ntrans;
    leaving = true;
    cepheus_af_down();
    assert(ntrans == before);
    idle();
    reset(main);
    cepheus_af_start();
    fail = ntrans + 1;
    cepheus_af_move(720);
    idle();
    reset(main);
    cepheus_af_start();
    bob = false;
    cepheus_af_move(720);
    idle();
    reset(main);
    cepheus_af_start();
    drop = true;
    cepheus_af_down();
    assert(broken && cepheus_vaf_pin && supply_gpio_switched[3]);
    drop = false;
    cepheus_af_down();
    idle();
}
int main(void) {
    test(true);
    test(false);
    puts("Cepheus AF host checks passed");
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver", nargs="?", type=Path, default=REFERENCE)
    parser.add_argument("--stock", action="store_true", help="also check both MIUI modules in fw-camera/")
    args = parser.parse_args()
    if args.stock:
        check_stock()
    driver = args.driver
    if driver.is_dir():
        driver /= "drivers/board/camera.c"
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "test.c"
        path.write_text(harness(driver))
        binary = Path(tmp) / "test"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I", driver.parent, path, "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
