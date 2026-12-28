#!/usr/bin/env python3
"""Extend the cepheus rear camera driver in memory after rear-power.py.

cam_rear_af=1 reads only the Semco module identity and focus calibration
after a successful sensor ID. cam_rear_af=2 also permits lens control during
real cam=5 sessions. The default leaves both EEPROM and VAF alone.
"""

EEPROM = r'''/* Semco V12.5.1.0.RFAMIXM EEPROMDriverData and ProbeEEPROM.
 * The module's slave is 0xa2 on each sensor's own CCI master. There is
 * no fallback scan. Only read vendor, product and the two AF endpoints.
 * Actuator selection is by module, as in CamX. Neither module specifies
 * a separate actuator ID register. Never interpret a bus ACK as an ID. */
struct cepheus_calibration {
	uint16_t macro, infinity;
};

static unsigned
cepheus_af_mode(void)
{
	uint32_t mode = 0;
	const bool main = cepheus_main();
	if (cepheus_camera() && !cepheus_front() && powered && !broken && !leaving &&
	    ctab && ctab->id == (main ? 0x586u : 0x481u) &&
	    cci_bus.pins.sda == (main ? 19u : 17u) && cci_bus.pins.scl == (main ? 20u : 18u) &&
	    TLMM_OFFSET(main ? 24 : 95) == (main ? 0x518000 : 0x95f000) &&
	    PE_parse_boot_argn("cam_rear_af", &mode, sizeof(mode))) {
		return mode;
	}
	return 0;
}

static bool
cepheus_eeprom(uint8_t offset, uint8_t *bytes, unsigned count)
{
	const uint8_t address[] = { 0, offset };
	return !broken && !leaving && i2c_transfer(&cci_bus, 0x51, address, sizeof(address), bytes, count);
}

static bool
cepheus_calibrate(struct cepheus_calibration *cal)
{
	const bool main = cepheus_main();
	uint8_t values[2][6] = { { 0 } };

	if (!supply_gpio_switched[2] || (rd(GPIO_IO(132)) & (IO_PAD | IO_LATCH)) != (IO_PAD | IO_LATCH)) {
		return false;
	}
	/* VIO is already on for the sensor. Leave it on until sensor shutdown. */
	wait_ms(10);
	for (unsigned i = 0; i < 2; i++) {
		uint8_t *v = values[i];
		if (!cepheus_eeprom(1, v, 1) || !cepheus_eeprom(13, v + 1, 1) ||
		    v[0] != 3 || v[1] != 40 ||
		    !cepheus_eeprom(main ? 0x54 : 0x5a, v + 2, 2) ||
		    !cepheus_eeprom(main ? 0x60 : 0x52, v + 4, 2)) {
			say("camera: %s AF EEPROM unavailable or unrecognized vendor=%u product=%u\n", hw->chip, v[0], v[1]);
			return false;
		}
	}
	cal->macro = (uint16_t)(values[0][2] << 8 | values[0][3]);
	cal->infinity = (uint16_t)(values[0][4] << 8 | values[0][5]);
	bool ok = !memcmp(values[0], values[1], sizeof(values[0])) && cal->infinity &&
	    cal->infinity < cal->macro && cal->macro < 1023;
	say("camera: %s AF EEPROM vendor=3 product=40 macro=%u infinity=%u valid=%u\n",
	    hw->chip, cal->macro, cal->infinity, ok);
	return ok;
}

'''


POWER = r'''/* The two Semco modules have actuator type 2 and empty deInitSettings.
 * CamX ParkLens moves only type 0 to a stop. Release the claimed gate
 * without another bus transaction, including during forced quiesce. */
static struct cepheus_calibration cepheus_af_limits;
static unsigned cepheus_vaf_pin;

static void
cepheus_af_down(void)
{
	unsigned pin = cepheus_vaf_pin;
	__atomic_store_n(&af_position, DARWIN_CAMERA_NO_FOCUS, __ATOMIC_RELAXED);
	if (!pin || !supply_gpio_switched[3]) {
		cepheus_vaf_pin = 0;
		return;
	}
	if (!cepheus_switch(3, pin, false) || (rd(GPIO_IO(pin)) & IO_PAD)) {
		give_up("VAF did not return to idle");
		return;
	}
	if (pin == 95) {
		wait_ms(1);
	}
	cepheus_vaf_pin = 0;
}

'''


FOCUS = r'''/* The contrast search in camera_device.c uses logical positions
 * 16 (near) through 768 (far), in steps up to 48. Map only to the
 * measured interval. Do not extrapolate beyond either calibrated end. */
enum { CEPHEUS_NEAR = 16, CEPHEUS_FAR = 768, CEPHEUS_AF_STEP = 48 };

static bool
cepheus_af_session(void)
{
	return !broken && !leaving && !session_stopping() && darwin_open && !darwin_switch_to &&
	    powered && darwin_source == SOURCE_SENSOR;
}

static bool
cepheus_af_bus(void)
{
	if (!cepheus_af_session()) {
		say("camera: %s AF cancelled, open=%u switch=%u stopping=%u\n",
		    hw->chip, darwin_open, darwin_switch_to, session_stopping());
		return false;
	}
	if (cepheus_vaf_pin != (cepheus_main() ? 24u : 95u) || !supply_gpio_switched[3] ||
	    (rd(GPIO_IO(cepheus_vaf_pin)) & (IO_PAD | IO_LATCH)) != (IO_PAD | IO_LATCH) ||
	    !cepheus_regulated(PPID_BOB, false)) {
		say("camera: %s AF lost VAF GPIO%u or BOB\n", hw->chip, cepheus_vaf_pin);
		return false;
	}
	return true;
}

static bool
cepheus_af_write(const uint8_t *bytes, unsigned length)
{
	uint8_t address = cepheus_main() ? 0x72 : 0x0c;
	if (!cepheus_af_bus()) {
		return false;
	}
	if (!i2c_transfer(&cci_bus, address, bytes, length, NULL, 0)) {
		say("camera: %s AF write failed, slave=%#x reg=%#x data=%#x\n",
		    hw->chip, address, bytes[0], length == 3 ? (bytes[1] << 8) | bytes[2] : bytes[1]);
		return false;
	}
	return true;
}

static bool
cepheus_af_init(void)
{
	if (cepheus_main()) {
		/* Semco LC898217XC op 4: poll byte 0xb3 for zero. Allow a
		 * bounded startup window on the GPIO bus. As in MiCode's
		 * cam_cci_i2c_poll, space status reads by 1 ms. Retry only
		 * the read. Never send a DAC write before a confirmed zero. */
		uint8_t reg = 0xb3, value = 0xff;
		unsigned reads = 0;
		enum { POLL_LIMIT = 25 };
		for (unsigned i = 0; i < POLL_LIMIT; i++) {
			if (i) {
				spin_us(1000);
			}
			if (!cepheus_af_bus()) {
				return false;
			}
			if (!i2c_transfer(&cci_bus, 0x72, &reg, 1, &value, 1)) {
				continue;
			}
			reads++;
			if (!value) {
				say("camera: IMX586 AF LC898217XC 0x72:0xb3 ready, attempts=%u reads=%u\n", i + 1, reads);
				return true;
			}
		}
		say("camera: IMX586 AF LC898217XC 0x72:0xb3 timeout, attempts=%u reads=%u last=%#x\n", POLL_LIMIT, reads, value);
		return false;
	}
	/* AK7374: two position bytes followed by active mode. */
	static const uint8_t init[][2] = { { 0, 0x3c }, { 1, 0 }, { 2, 0 } };
	for (unsigned i = 0; i < sizeof(init) / sizeof(*init); i++) {
		if (!cepheus_af_write(init[i], sizeof(init[i]))) {
			return false;
		}
		spin_us(100);
	}
	return true;
}

static bool
cepheus_af_position(uint32_t position)
{
	if (position < CEPHEUS_NEAR || position > CEPHEUS_FAR) {
		return false;
	}
	const struct cepheus_calibration *cal = &cepheus_af_limits;
	uint32_t span = cal->macro - cal->infinity;
	uint32_t dac = cal->infinity + span * (CEPHEUS_FAR - position) / (CEPHEUS_FAR - CEPHEUS_NEAR);
	uint16_t data = (uint16_t)(cepheus_main() ? dac : dac << 6);
	uint8_t out[] = { cepheus_main() ? 0x84 : 0x00, (uint8_t)(data >> 8), (uint8_t)data };
	if (!cepheus_af_write(out, sizeof(out))) {
		return false;
	}
	__atomic_store_n(&af_position, position, __ATOMIC_RELAXED);
	return true;
}

static void
cepheus_af_start(void)
{
	if (cepheus_af_mode() != 2 || !cepheus_af_session() || cepheus_vaf_pin ||
	    !cepheus_calibrate(&cepheus_af_limits)) {
		return;
	}
	/* DT actuator@0 and @3 have separate active-high 2.8 V switches
	 * downstream of BOB. Do not change the retained regulator votes. */
	const bool main = cepheus_main();
	unsigned pin = main ? 24 : 95;
	if (!healthy() || !cepheus_regulated(PPID_BOB, true) || !cepheus_af_session()) {
		return;
	}
	uint32_t cfg = rd(GPIO_CFG(pin));
	if ((cfg & CFG_FUNCTION(15)) || ((cfg & CFG_EGPIO_PRESENT) && !(cfg & CFG_EGPIO_ENABLE)) ||
	    (rd(GPIO_IO(pin)) & (IO_PAD | IO_LATCH))) {
		say("camera: VAF GPIO%u is not idle, leaving AF disabled\n", pin);
		return;
	}
	cepheus_vaf_pin = pin;
	if (cepheus_switch(3, pin, true)) {
		wait_ms(main ? 5 : 10);
		if (cepheus_af_init() && cepheus_af_position(CEPHEUS_FAR)) {
			say("camera: %s AF %s ready at infinity, VAF GPIO%u\n",
			    hw->chip, main ? "LC898217XC" : "AK7374", pin);
			return;
		}
	}
	say("camera: %s AF initialization failed\n", hw->chip);
	cepheus_af_down();
}

static void
cepheus_af_move(uint32_t position)
{
	uint32_t old = __atomic_load_n(&af_position, __ATOMIC_RELAXED);
	if (old == DARWIN_CAMERA_NO_FOCUS || position == old || position < CEPHEUS_NEAR || position > CEPHEUS_FAR ||
	    (old > position ? old - position : position - old) > CEPHEUS_AF_STEP) {
		return;
	}
	if (!cepheus_af_position(position)) {
		say("camera: %s AF disabled after a failed move\n", hw->chip);
		cepheus_af_down();
	}
}

'''


def apply(text):
    """Return a patched copy, failing on a changed anchor or second application."""
    def replace(old, new):
        nonlocal text
        if text.count(old) != 1:
            raise ValueError(f"Unexpected camera driver near {old[:64]!r}")
        text = text.replace(old, new)

    # Main-sensor VANA is S5A. A BOB check for its lens still needs the
    # BOB minimum, independent of which camera is currently selected.
    replace("min_mv = hw->vana.mv;\n\t\tmax_mv = 4000;", "min_mv = 3008;\n\t\tmax_mv = 4000;")
    replace("found_supply_cfg[3], found_supply_io[3]", "found_supply_cfg[4], found_supply_io[4]")
    replace("static bool supply_gpio_switched[3];", "static bool supply_gpio_switched[4];")
    replace("spin_us(which == 2 ? hw->vio.ramp_us : 10);",
            "spin_us(which == 3 ? 135 : which == 2 ? hw->vio.ramp_us : 10);")
    replace('which == 2 ? "VIO" : cepheus_gate_name()', 'which == 3 ? "VAF" : which == 2 ? "VIO" : cepheus_gate_name()')
    anchor = "static bool\nread_chip_id(void)"
    replace(anchor, EEPROM + anchor)
    replace("\treturn (chip & ctab->id_mask) == (ctab->id & ctab->id_mask);", r'''	bool matched = (chip & ctab->id_mask) == (ctab->id & ctab->id_mask);
	if (matched && cepheus_af_mode() == 1) {
		struct cepheus_calibration cal;
		(void)cepheus_calibrate(&cal);
		show_pin(cepheus_main() ? 24 : 95, "VAF (read only)");
		(void)cepheus_regulated(PPID_BOB, true);
	}
	return matched;''')
    anchor = "static void\naf_down(void)\n{"
    replace(anchor, POWER + anchor + r'''
	if (cepheus_camera()) {
		cepheus_af_down();
		return;
	}''')
    replace("return !darwin_streaming && !powered &&", "return !cepheus_vaf_pin && !supply_gpio_switched[3] &&\n\t    !darwin_streaming && !powered &&")
    anchor = "static const char *darwin_res(void);"
    replace(anchor, FOCUS + anchor)
    anchor = "\tdarwin_sensor_on = true;"
    replace(anchor, """	if (cepheus_camera()) {
		cepheus_af_start();
		if (broken || session_stopping()) {
			return false;
		}
	}
""" + anchor)
    replace("\taf_up(darwin_source == SOURCE_SENSOR);", """	if (!cepheus_camera()) {
		af_up(darwin_source == SOURCE_SENSOR);
	}""")
    replace("\t\tif (focus) {\n\t\t\taf_move(position);", """		if (focus && cepheus_camera()) {
			cepheus_af_move(position);
		} else if (focus) {
			af_move(position);""")
    replace("\t\tdarwin_ask.focus = c.a;", """		if (sm8150() && (!darwin_streaming || darwin_switch_to ||
		    __atomic_load_n(&af_position, __ATOMIC_RELAXED) == DARWIN_CAMERA_NO_FOCUS)) {
			lck_mtx_unlock(&darwin_lock);
			return EINVAL;
		}
		darwin_ask.focus = c.a;""")
    replace("\tf.focus = af_position;", "\tf.focus = __atomic_load_n(&af_position, __ATOMIC_RELAXED);")
    anchor = "\t\t\tuint32_t fsr = rd(smmu_context + SMMU_CB_FSR);"
    replace(anchor, anchor + """
			if (cepheus_vaf_pin && !cepheus_regulated(PPID_BOB, false)) {
				cepheus_af_down();
			}""")
    anchor = "darwin_stop(const char *why)\n{\n\tlck_mtx_lock(&darwin_lock);\n\tdarwin_streaming = false;"
    replace(anchor, anchor + "\n\tdarwin_ask.focus_pending = false;")
    return text
