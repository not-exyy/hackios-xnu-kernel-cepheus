#!/usr/bin/env python3
"""Speed up only the two Semco Sony startup tables in the rear Darwin driver."""


def one(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Unexpected camera driver near {old[:64]!r}")
    return text.replace(old, new)


WRITER = r'''/* The Semco V1.3.1 modules specify frequency mode 1. The cepheus
 * i2c_freq_400Khz_cci0 node has 56 low and 38 high ticks at 37.5 MHz.
 * Allow 2 us for each phase here, plus GPIO overhead. Keep the slow
 * take/recovery, START, STOP and release on every register. Do not
 * assume an auto-increment range for the vendor's private registers. */
static bool
cepheus_table_byte(const struct i2c_gpio *pins, uint8_t byte)
{
	unsigned wire = ((unsigned)byte << 1) | 1;    /* release SDA for ACK */
	for (unsigned mask = 0x100; mask; mask >>= 1) {
		i2c_gpio_line(pins->sda, (wire & mask) != 0);
		spin_us(2);
		i2c_gpio_line(pins->scl, true);
		for (unsigned stretched = 0; !i2c_gpio_level(pins->scl); stretched++) {
			if (stretched == 100) {
				i2c_gpio_line(pins->scl, false);
				return false;
			}
			i2c_gpio_half_bit();   /* preserve the 100 x 5 us stretch budget */
		}
		spin_us(2);
		bool nack = mask == 1 && i2c_gpio_level(pins->sda);
		i2c_gpio_line(pins->scl, false);
		if (nack) {
			return false;
		}
	}
	return true;
}

static bool
cepheus_table_write(const uint8_t *out, unsigned n)
{
	if (!bus_take(&cci_bus)) {
		return false;
	}
	i2c_start(&cci_bus);
	bool ok = cepheus_table_byte(&cci_bus.pins, (uint8_t)(sensor_address() << 1));
	for (unsigned i = 0; ok && i < n; i++) {
		ok = cepheus_table_byte(&cci_bus.pins, out[i]);
	}
	i2c_stop(&cci_bus);
	bus_give_back(&cci_bus);
	return ok;
}

'''

SELECT = r'''	const bool main = cepheus_main();
	const bool fast = (!strcmp(name, "init") || !strcmp(name, "res0")) &&
	    cepheus_camera() && !cepheus_front() && powered && ctab->slave == 0x34 &&
	    ctab->id == (main ? 0x586u : 0x481u) &&
	    cci_bus.pins.sda == (main ? 19u : 17u) && cci_bus.pins.scl == (main ? 20u : 18u);
	const uint64_t started = fast ? now_us() : 0;
'''

REPORT = r'''	if (fast) {
		say("camera: %s table=%s writes=%u half_us=2 elapsed_us=%llu\n",
		    hw->chip, name, count, (unsigned long long)(now_us() - started));
	}
'''


def apply(s):
    """Apply in memory, after the rear camera stages of prepare-darwin.py."""
    anchor = "/* One of the sensor's tables written in order, as Android's sensor driver writes it. */"
    start = s.index(anchor)
    end = s.index("static bool csiphy_running;", start)
    table = s[start:end]
    loop = "\tfor (uint32_t i = 0; i < count; i++) {"
    table = one(table, loop, SELECT + loop)
    call = "i2c_transfer(&cci_bus, sensor_address(), out, n, NULL, 0)"
    table = one(table, f"if (broken || !{call})",
                f"if (broken || !(fast ? cepheus_table_write(out, n) : {call}))")
    log = """\tsay("camera: the sensor's """
    table = one(table, log, REPORT + log)
    return s[:start] + WRITER + table + s[end:]
