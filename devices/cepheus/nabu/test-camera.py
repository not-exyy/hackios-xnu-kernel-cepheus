#!/usr/bin/env python3
"""Check cepheus TLMM addressing and mode selection with its S5K3T1 table."""
import re
import hashlib
import runpy
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TOP = Path(__file__).resolve().parents[3]
DARWIN = TOP / "references/cepheus-darwin-nabu"
board = DARWIN / "drivers/board"
camera = (board / "camera.c").read_text()
soc = (DARWIN / "arch/arm64/boot/dts/cepheus/soc.dtsi").read_text()
offsets = ",".join(re.search(r"gpio-offsets = <([^>]+)>", soc)[1].split())

stock = (TOP / "build/cepheus-a640-stock/cepheus-v2.dtb").read_bytes()
assert hashlib.sha256(stock).hexdigest() == "e763ea42a69c53c21d0bb720dbe8372d7647bf585b9064e1320739b86fb2ba9c"
tree = runpy.run_path(str(TOP / "devices/cepheus/nabu/wifi/check_dtb.py"))["tree"](stock)
sensor = tree["/soc/qcom,cci@ac4b000/qcom,cam-sensor@2"]
rear = tree["/soc/qcom,cci@ac4b000/qcom,cam-sensor@0"]
assert struct.unpack(">I", sensor["sensor-position-roll"]) == (270,)
assert struct.unpack(">I", rear["sensor-position-roll"]) == (90,)
pins = struct.unpack(">9I", sensor["gpios"])[1::3]
gate, = struct.unpack(">I", sensor["gpio-vana"])
assert pins[gate] == 118
assert sensor["gpio-req-tbl-label"].split(bytes(1))[gate] == b"CAM_VANA2"
for key in ("rgltr-min-voltage", "rgltr-max-voltage"):
    assert struct.unpack_from(">I", sensor[key], 8)[0] == 3_000_000
cepheus = (DARWIN / "arch/arm64/boot/dts/cepheus/board.dts").read_text()
assert 'vana-gpio = <118>;' in cepheus and 'vdig = "rail ldoa17 3000mV";' in cepheus
assert re.search(r'chip = "S5K3T1";[^}]*\n\s*upside-down;', cepheus)
tlmm_config = camera[camera.index("static vm_offset_t tlmm;"):camera.index('#include "tlmm.h"')]
table = (TOP / "fw-camera/camera-s5k3t1.tab").read_bytes()
assert table[:8] == b"RWCTAB02"
count, = struct.unpack_from("<I", table, 36)
modes = [struct.unpack_from("<12I", table, 40 + i * 48) for i in range(count)]
assert count == 2 and all(mode[4:7] == (4, 0, 19) for mode in modes)
# Power sequences and register tables each have a 12-byte header and 12-byte entries.
offset = 40 + count * 48
for sequence in (b"pwrup", b"pwrdn"):
    label, length = struct.unpack_from("<8sI", table, offset)
    assert label.rstrip(b"\0") == sequence
    offset += 12 + length * 12
table_count, = struct.unpack_from("<I", table, offset)
offset += 4
sizes = []
for _ in range(table_count):
    label, length = struct.unpack_from("<8sI", table, offset)
    sizes.append((label.rstrip(b"\0"), length))
    offset += 12 + length * 12
assert sizes == [(b"res0", 81), (b"res1", 81), (b"on", 1), (b"off", 1),
                 (b"holdon", 1), (b"holdoff", 1), (b"init", 586), (b"tpgoff", 1)]
assert offset == len(table) == 9428
cases = ",\n".join("{" + ", ".join(map(str, mode)) + "}" for mode in modes)
decl = re.search(r"struct ctab_mode \{.*?\n\};", camera, re.S)[0]
raw10 = re.search(r"(?m)^#define RAW10_DT .+$", camera)[0]
selection = camera[camera.index("#define DARWIN_MOST_PIXELS"):camera.index("/* Load the requested or default mode")]
source = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define _DARWIN_BOARD_H
typedef uintptr_t vm_offset_t;
static const unsigned offsets[] = {{ {offsets} }};
static struct {{
    struct {{ unsigned size; const unsigned *offsets; }} pins;
}} board = {{ .pins = {{ .size = 0xd9b000, .offsets = offsets }} }};
#define darwin_board() (&board)
static uint32_t rd(uintptr_t address) {{ (void)address; return 0; }}
static void wr(uintptr_t address, uint32_t value) {{ (void)address; (void)value; }}
{tlmm_config}
#include "tlmm.h"

{decl}
{raw10}
{selection}
static const struct ctab_mode modes[] = {{ {cases} }};

int main(void)
{{
    tlmm = 0x03000000;
    assert(GPIO_CFG(33) == 0x03921000 && GPIO_IO(34) == 0x03922004);
    assert(GPIO_CFG(54) == 0x03d36000 && GPIO_CFG(15) == 0x0390f000);
    assert(GPIO_CFG(118) == 0x03d76000);
    assert(GPIO_IO(132) == 0x03d84004 && GPIO_IO(132) < tlmm + TLMM_SIZE);
    board.pins.size = 0;
    board.pins.offsets = NULL;
    assert(TLMM_SIZE == 0x100000 && GPIO_CFG(132) == 0x03084000);
    uint32_t mode = darwin_default_mode(modes, {count});
    assert(mode < {count} && modes[mode].width == 2592 && modes[mode].height == 1940);
    struct ctab_mode small = modes[mode];
    small.width = 1600;
    small.height = 1200;
    struct ctab_mode alternate[] = {{ modes[mode], small }};
    assert(darwin_default_mode(alternate, 2) == 1);
    alternate[1].data_type = 0;
    assert(darwin_default_mode(alternate, 2) == 0);
    alternate[0].lanes = 0;
    assert(darwin_default_mode(alternate, 2) == 2);
    return 0;
}}
"""
assert '#define TLMM_WHOLE_CONTROLLER   1\n#include "tlmm.h"' in camera
assert '"camera-s5k3t1.tab", REGS_SMIA, 1, 2' in camera
with tempfile.TemporaryDirectory() as work:
    work = Path(work)
    generated = work / "camera-s5k3t1.tab"
    subprocess.run([sys.executable, DARWIN / "components/camera/tools/camsensor.py",
                    TOP / "fw-camera/com.qti.sensormodule.ofilm_s5k3t1.bin", generated],
                   check=True, stdout=subprocess.DEVNULL)
    assert generated.read_bytes() == table
    path = work / "probe.c"
    path.write_text(source)
    subprocess.run(["cc", "-std=c11", "-Wextra", "-Wall", "-Werror", "-I", board, path, "-o", work / "probe"], check=True)
    subprocess.run([work / "probe"], check=True)
print("Cepheus camera stock orientation, VDIG, TLMM and S5K3T1 table and mode checks passed")
