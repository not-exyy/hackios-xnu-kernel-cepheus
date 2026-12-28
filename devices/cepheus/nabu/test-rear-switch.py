#!/usr/bin/env python3
"""Replay rear sensor programming against a mock GPIO bus, without hardware.

Optionally pass a prepared kernel tree or camera.c. With --stock verify the
Semco modules and replay the three pinned init/res0 pairs from fw-camera/.
"""
import argparse
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REFERENCE = HERE.parents[2] / "references/cepheus-darwin-nabu"


def stock():
    api = runpy.run_path(str(HERE / "rear-modes.py"))
    decode = runpy.run_path(str(HERE / "test-rear-modes.py"))["decode"]
    for profile, spec in api["PROFILES"].items():
        module = api["FW"] / f"com.qti.sensormodule.semco_{spec.chip}.bin"
        data = api["checked"](module, spec.module_sha256)
        # Parameter Parser V1.3.1, second entry -> sensorDriver.
        assert b"Parameter Parser V1.3.1" in data[:0x60]
        at, = struct.unpack_from("<I", data, 0x98)
        pool, = struct.unpack_from("<Q", data, at + 24 + 8)
        head, _, blocks = decode(api["camera_table"](profile))
        assert struct.unpack_from("<7Q", data, pool + 5 * 8) == (*head[1:7], 1)
        for key in ("init", "res0"):
            rows = blocks[key]
            assert all(v < 256 and row == [2, 1, 0, 0, 0] for _, v, *row in rows)
            entries = ",".join("{" + ",".join(map(str, row)) + "}" for row in rows)
            yield (f'reset({head[5]}); rows = (struct ctab_entry[]){{{entries}}}; count = {len(rows)};'
                   f' assert(sensor_table("{key}")); assert(done == count && !slow && us == 144 * count);')


def harness(driver, use_stock):
    api = runpy.run_path(str(HERE / "rear-switch.py"))
    text = driver.read_text()
    if "cepheus_main(void)" not in text:
        text = runpy.run_path(str(HERE / "rear-power.py"))["apply"](text)
    if "cepheus_table_write(" not in text:
        original = text
        text = api["apply"](text)
        marker = "static bool csiphy_running;"
        assert text.startswith(original[:original.index("/* One of the sensor's tables written")])
        assert text.endswith(original[original.index(marker):])
    assert text.count(api["WRITER"]) == text.count(api["SELECT"]) == text.count(api["REPORT"]) == 1
    try:
        api["apply"](text)
    except ValueError:
        pass
    else:
        raise AssertionError("duplicate patch was accepted")

    def part(start, end):
        i = text.index(start)
        return text[i:text.index(end, i)]

    return "".join((
        MOCK,
        part("static bool\ncepheus_front(void)", "static void\nshow_pin"),
        part("struct ctab_head {", "static const struct ctab_head *ctab;"),
        BUS,
        part("static uint8_t\nsensor_address(void)", "static bool chip_enable_switched"),
        part(api["WRITER"], "static bool csiphy_running;"),
        TEST, "\n".join(stock()) if use_stock else "",
        '\nputs("Cepheus rear switch GPIO checks passed");\n}\n',
    ))


MOCK = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define say(...) do { if (0) printf(__VA_ARGS__); } while (0)
static bool broken, powered, available;
static void give_up(const char *why) { (void)why; broken = true; }
static bool sm8150(void) { return true; }
static struct { const char *chip; } sensor, *hw = &sensor;
'''

BUS = r'''
static struct ctab_head header, *ctab = &header;
static struct ctab_entry sample[] = {{0x0136, 0x18, 2, 1, 0, 0, 20}, {0x0137, 0, 2, 1, 0, 0, 0}};
static struct ctab_entry *rows;
static unsigned count, done, slow, starts, stops, released, pulses, nack, stretch, us;
static bool sda, scl;
static uint8_t data;
struct i2c_gpio { unsigned sda, scl; };
struct bus { struct i2c_gpio pins; };
static struct bus cci_bus;
static const struct ctab_entry *ctab_find(const char *name, uint32_t *n) {
    (void)name;
    *n = count;
    return rows;
}
static uint64_t now_us(void) { return us; }
static void spin_us(unsigned n) { us += n; }
static void i2c_gpio_half_bit(void) { spin_us(5); }
static bool bus_take(struct bus *b) { assert(b == &cci_bus && starts == released); return available; }
static void i2c_start(struct bus *b) { (void)b; starts++; pulses = 0; }
static void i2c_stop(struct bus *b) {
    (void)b;
    assert(!scl && starts == stops + 1);
    stops++;
    if (pulses == 36 && !nack) done++;
}
static void bus_give_back(struct bus *b) { (void)b; assert(++released == stops); }
static void i2c_gpio_line(unsigned pin, bool high) {
    if (pin == cci_bus.pins.sda) {
        assert(!scl);
        sda = high;
        return;
    }
    assert(pin == cci_bus.pins.scl && scl != high);
    scl = high;
    if (scl && ++pulses % 9) data = (uint8_t)((data << 1) | sda);
}
static bool i2c_gpio_level(unsigned pin) {
    assert(scl);
    if (pin == cci_bus.pins.scl) {
        if (stretch) { stretch--; return false; }
        return true;
    }
    assert(pin == cci_bus.pins.sda && sda && !(pulses % 9) && pulses <= 36 && done < count);
    uint16_t reg = rows[done].address;
    uint8_t wanted[] = {0x34, (uint8_t)(reg >> 8), (uint8_t)reg, (uint8_t)rows[done].data};
    assert(data == wanted[pulses / 9 - 1]);
    return pulses == 9 * nack;
}
static bool i2c_transfer(struct bus *b, uint8_t addr, const uint8_t *out, unsigned n,
                         uint8_t *in, unsigned m) {
    assert(b == &cci_bus && addr == ctab->slave / 2 && n == 3 && out && !in && !m);
    slow++;
    return true;
}
'''

TEST = r'''
static void reset(unsigned chip) {
    hw->chip = chip == 0x586 ? "IMX586" : "IMX481";
    cci_bus.pins = chip == 0x586 ? (struct i2c_gpio){19,20} : (struct i2c_gpio){17,18};
    ctab->slave = 0x34;
    ctab->id = chip;
    broken = false;
    powered = available = true;
    rows = sample;
    count = 2;
    done = slow = starts = stops = released = pulses = nack = stretch = us = 0;
}
int main(void) {
    reset(0x586);
    stretch = 100;
    assert(sensor_table("init") && done == 2 && us == 2 * 144 + 20 + 500 && released == 2);
    for (unsigned i = 1; i <= 4; i++) {
        reset(0x481);
        nack = i;
        assert(!sensor_table("res0") && broken && pulses == 9 * i && released == 1 && !slow);
    }
    reset(0x481);
    stretch = 101;
    assert(!sensor_table("init") && broken && pulses == 1 && us == 502 && released == 1);
    reset(0x586);
    available = false;
    assert(!sensor_table("init") && broken && !starts && !slow);
    reset(0x586);
    broken = true;
    assert(!sensor_table("init") && !starts && !slow);
    reset(0x481);
    assert(sensor_table("holdon") && sensor_table("on") && sensor_table("off"));
    hw->chip = "S5K3T1";
    assert(sensor_table("init") && !starts && slow == 8);
    reset(0x586);
    cci_bus.pins.sda = 17;
    assert(sensor_table("init") && !starts && slow == 2);
    reset(0x481);
    ctab->id = 0x586;
    assert(sensor_table("res0") && !starts && slow == 2);
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path, nargs="?", default=REFERENCE)
    parser.add_argument("--stock", action="store_true")
    args = parser.parse_args()
    driver = args.driver / "drivers/board/camera.c" if args.driver.is_dir() else args.driver
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "test"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", binary],
                       input=harness(driver, args.stock), text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
