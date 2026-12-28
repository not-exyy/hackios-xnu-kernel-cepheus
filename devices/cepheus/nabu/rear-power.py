#!/usr/bin/env python3
"""Extend the pinned cepheus camera.c in memory, after camera-session-darwin.

The board port supplies sensor_hw.vdig_gpio and checks each wiring tuple in
sensors_from_board().  The two semco modules are stock cell-index 0 and 3.
This stage observes PMIC state. The separate rear-s5a.py stage requests
the IMX586 ACTIVE voltage floor on the verified 1840 mV boot state.
"""


def _one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unexpected camera driver near {old[:64]!r}")
    return source.replace(old, new)


SENSORS = r'''
static bool
cepheus_main(void)
{
	return sm8150() && hw->chip && !strcmp(hw->chip, "IMX586");
}

static bool
cepheus_camera(void)
{
	return cepheus_front() || cepheus_main() || (sm8150() && hw->chip && !strcmp(hw->chip, "IMX481"));
}
'''


PMIC = r'''/* PM8150 S5A is the HFSMPS510 at SID 1, 0x1400 + 4 * 0x300.
 * The SMPS base and stride are in stock PmicDxe.efi at 0x2ccb4.
 * Only observe the retained outputs. The DTB's min/max pairs apply to
 * the upstream regulators, not the voltages at the sensor's die. */
enum { PPID_L17A = 0x150, PPID_BOB = 0x5a0, PPID_L3C = 0x542, PPID_S5A = 0x120 };

static uint16_t
cepheus_vana_ppid(void)
{
	return cepheus_main() ? PPID_S5A : PPID_BOB;
}

static bool
cepheus_regulated(uint16_t ppid, bool report)
{
	const char *name;
	uint8_t kind, subtype;
	unsigned min_mv, max_mv;
	switch (ppid) {
	case PPID_L17A:
		name = "L17A";
		kind = 4;
		subtype = 0x7d;
		min_mv = hw->vdig.mv;
		max_mv = cepheus_main() ? 3008 : 3000;
		break;
	case PPID_L3C:
		name = "L3C";
		kind = 4;
		subtype = 0x6b;
		min_mv = max_mv = 1200;
		break;
	case PPID_BOB:
		name = "BOB";
		kind = 0x29;
		subtype = 5;
		min_mv = hw->vana.mv;
		max_mv = 4000;
		break;
	case PPID_S5A:
		name = "S5A";
		kind = 3;
		subtype = 0x0a;
		min_mv = hw->vana.mv;
		max_mv = 2040;
		break;
	default:
		return false;
	}
'''


GATES = r'''/* IMX586 has its switch on VDIG. IMX481 and S5K3T1 switch VANA.
 * The stock @3 GPIO label says VDIG3 but gpio-vana selects index 2,
 * the property consumed by Xiaomi's cam_sensor_util.c. */
static unsigned
cepheus_supply_pin(const struct darwin_camera_supply *s)
{
	return s == &hw->vana ? hw->vana_gpio : s == &hw->vdig ? hw->vdig_gpio : hw->vio.gpio;
}

static const char *
cepheus_gate_name(void)
{
	return cepheus_front() ? "CAM_VANA2" : cepheus_main() ? "CAM_VDIG0" : "CAM_VANA3";
}

'''


PREFLIGHT = r'''/* Accept only the vendor module's supply sequence, ID transfer and lane assignment.
 * A pin or table mismatch must fail before enabling even the first rail. */
static bool
cepheus_preflight(const struct ctab_entry *up, unsigned n)
{
#define POWER_STEP(k, v, us) { .address = (k), .data = (v), .delay_us = (us) }
	static const struct ctab_entry front_on[] = {
		POWER_STEP(1, 1, 0), POWER_STEP(3, 1, 0), POWER_STEP(2, 1, 0),
		POWER_STEP(8, 1, 1000), POWER_STEP(0, 19200, 2000)
	};
	static const struct ctab_entry front_off[] = {
		POWER_STEP(6, 0, 1000), POWER_STEP(0, 0, 1000), POWER_STEP(8, 0, 0),
		POWER_STEP(2, 0, 0), POWER_STEP(3, 0, 0), POWER_STEP(1, 0, 0)
	};
	const bool main = cepheus_main(), front = cepheus_front();
	const uint16_t supply = main ? 0 : 1;
	const uint32_t reset_delay = main ? 2000 : 1000;
	const struct ctab_entry rear_on[] = {
		POWER_STEP(1, supply, 0), POWER_STEP(2, supply, 0), POWER_STEP(3, supply, 0),
		POWER_STEP(0, 19200, 0), POWER_STEP(8, 1, reset_delay)
	};
	const struct ctab_entry rear_off[] = {
		POWER_STEP(8, 0, reset_delay), POWER_STEP(0, 0, 0), POWER_STEP(3, 0, 0),
		POWER_STEP(2, 0, 0), POWER_STEP(1, 0, 0)
	};
#undef POWER_STEP
	uint32_t count = 0;
	const struct ctab_entry *down = ctab_block(ctab_power, 2, "pwrdn", &count);
	const unsigned gate = main ? hw->vdig_gpio : hw->vana_gpio;
	const unsigned pins[] = { hw->mclk_pin, hw->sda, hw->scl, hw->reset, gate, hw->vio.gpio };
	const size_t up_bytes = front ? sizeof(front_on) : sizeof(rear_on);
	const size_t down_bytes = front ? sizeof(front_off) : sizeof(rear_off);

	if (broken || leaving || !pins_found || powered || !gate ||
	    ctab->slave != (front ? 0x5a : 0x34) || ctab->address_bytes != 2 || ctab->data_bytes != 2 ||
	    ctab->id_address != (front ? 0 : 0x16) || ctab->id != (front ? 0x3141 : main ? 0x0586 : 0x0481) ||
	    ctab->id_mask != (front || main ? 0xffffffffu : 0xffffu) || ctab->lane_assign != (main ? 0x210 : 0x3210) ||
	    n != up_bytes / sizeof(*up) || memcmp(up, front ? front_on : rear_on, up_bytes) ||
	    !down || count != down_bytes / sizeof(*down) || memcmp(down, front ? front_off : rear_off, down_bytes)) {
		return false;
	}
'''


def apply(source: str) -> str:
    """Return a patched copy. Leave the caller's mode and board selections intact."""
    # Keep the front-only sustained-mode guard and frame-counter diagnostics.
    # The PMIC, TLMM, MCLK, Titan and session ownership rules cover all three.
    start = source.index("static void\nshow_pin(")
    diag = source.index("static void\ncapture_sensor(")
    end = source.index("enum { SESSION_ACTIVE", diag)
    source = (source[:start] + SENSORS + "\n" +
              source[start:diag].replace("cepheus_front()", "cepheus_camera()") +
              source[diag:end] + source[end:].replace("cepheus_front()", "cepheus_camera()"))

    start = source.index("enum { PPID_L17A")
    stop = source.index("\tint channel = darwin_spmi_find(&arb, ppid, NULL);", start)
    source = source[:start] + PMIC + source[stop:]
    start = source.index("\t\t/* Restrict each PPID")
    stop = source.index('\t\t\terror = "unexpected peripheral";', start)
    source = source[:start] + "\t\tif (!error && (type[0] != kind || type[1] != subtype)) {\n" + source[stop:]
    start = source.index("\tbool voltage_ok = ppid == PPID_BOB")
    stop = source.index("\tbool ready = voltage_ok", start)
    source = source[:start] + r'''	bool voltage_ok = mv >= min_mv && mv <= max_mv;
	bool mode_ok = ctl[5] == 7 || ((ppid == PPID_BOB || ppid == PPID_S5A) && (ctl[5] == 4 || ctl[5] == 6));
''' + source[stop:]
    source = _one(source, "/* Both the downstream analog switch and the fixed VIO regulator are",
                  GATES + "/* Both the downstream switch and the fixed VIO regulator are")
    source = _one(source, 'which == 2 ? "VIO" : "CAM_VANA2"', 'which == 2 ? "VIO" : cepheus_gate_name()')

    start = source.index("\tif (cepheus_camera()) {", source.index("static bool\nsupply_on("))
    stop = source.index("\tif (s->kind == DARWIN_SUPPLY_LDO)", start)
    source = source[:start] + r'''	if (cepheus_camera()) {
		unsigned pin = cepheus_supply_pin(s);
		if (s != &hw->vio && !cepheus_regulated(s == &hw->vana ? cepheus_vana_ppid() : PPID_L17A, true)) {
			return false;
		}
		return !pin || cepheus_switch(supply_gpio(s), pin, true);
	}
''' + source[stop:]
    start = source.index("\t\tbool ok = s == &hw->vana ? cepheus_switch")
    stop = source.index('\t\t\tgive_up("a sensor supply failed to restore");', start)
    source = source[:start] + r'''		unsigned pin = cepheus_supply_pin(s);
		if (pin && !cepheus_switch(supply_gpio(s), pin, false)) {
''' + source[stop:]
    source = _one(source, """\t\tif (e->data != 0) {
			if (!up || !supply_on(s)) {""", """\t\t/* A zero in IMX586 pwrup selects the DT regulator defaults.
		 * The sequence direction determines whether to enable the gate. */
		if (e->data != 0 || (up && cepheus_main())) {
			if (!up || !supply_on(s)) {""")
    source = _one(source, "(supply_gpio_switched[0] || supply_gpio_switched[2])",
                  "(supply_gpio_switched[0] || supply_gpio_switched[1] || supply_gpio_switched[2])")
    source = _one(source, "!supply_gpio_switched[0] && !supply_gpio_switched[2]",
                  "!supply_gpio_switched[0] && !supply_gpio_switched[1] && !supply_gpio_switched[2]")

    start = source.index("/* Accept only the vendor module's S5K3T1")
    stop = source.index("\tfor (unsigned i = 0; i < sizeof(pins)", start)
    source = source[:start] + PREFLIGHT + source[stop:]
    source = _one(source, "S5K3T1 preflight failed", "cepheus sensor preflight failed")
    source = _one(source, "S5K3T1 power sequence failed", "cepheus sensor power sequence failed")
    source = _one(source, 'const char *names[] = { "bobc1", "ldoa17", "ldoc3" };',
                  'const char *names[] = { hw->vana.rail, hw->vdig.rail, "ldoc3" };')
    source = _one(source, 'show_pin(hw->vana_gpio, "CAM_VANA2");',
                  'show_pin(cepheus_main() ? hw->vdig_gpio : hw->vana_gpio, cepheus_gate_name());')
    return source.replace("cepheus_regulated(PPID_BOB,", "cepheus_regulated(cepheus_vana_ppid(),")
