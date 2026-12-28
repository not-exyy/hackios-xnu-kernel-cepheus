/* SPDX-License-Identifier: APSL-2.0
 * Mi 9 adaptation of shimoku74/arm64-opencore, arch/arm64/boot/src/picker.c
 * (fd4f040875bcaebe83d7922938510114214c5f56). See also XNU drivers/board/
 * spmi.h and buttons.c, cepheus/{soc.dtsi,board.dts}.
 *
 * Single boot CPU, MMU off. The caller supplies ticks() at 19.2 MHz.
 * Only the EE0 observer's read command register is written. Never change
 * a pin, its bias, interrupt state or any other PMIC register.
 */
#ifndef MI9_UEFI_KEYS_H
#define MI9_UEFI_KEYS_H

enum {
	MI9_KEYS_CORE = 0x0c440000,
	MI9_KEYS_CNFG = 0x0c40a000,
	MI9_KEYS_OBSERVER = 0x0e600000,
	MI9_KEYS_PON = 249,
	MI9_KEYS_GPIO6 = 262,

	/* Arbiter v5 extended read long, register [11:4], byte count minus one [2:0]. */
	MI9_KEYS_ID = (0x04 << 4) | 1,
	MI9_KEYS_LEVEL = (0x10 << 4) | 0,
	MI9_KEYS_CONFIG = (0x40 << 4) | 7,
};

static uint32_t
mi9_keys_load(uintptr_t addr)
{
	uint32_t value = *(volatile uint32_t *)addr;
	__asm__ volatile ("dsb sy" ::: "memory");
	return value;
}

static int
mi9_keys_transfer(unsigned channel, unsigned request, uint64_t *data)
{
	uintptr_t observer = MI9_KEYS_OBSERVER + 0x80u * channel;
	uint64_t start = ticks();

	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)observer = (1u << 27) | request;
	__asm__ volatile ("dsb sy" ::: "memory");

	/* Two milliseconds per request, also bounded if the counter stops. */
	for (unsigned poll = 0; poll < 8192; poll++) {
		uint32_t status = mi9_keys_load(observer + 0x08);
		if (status & 0x0e) return 0;  /* failed, denied or dropped */
		if (status & 1) {
			*data = mi9_keys_load(observer + 0x18);
			if (request == MI9_KEYS_CONFIG)
				*data |= (uint64_t)mi9_keys_load(observer + 0x1c) << 32;
			return 1;
		}
		if (ticks() - start >= 38400) break;
	}
	return 0;
}

/* The captured table also lists PON on channels 1 and 19 for other EEs.
 * Require both exact Mi 9 mappings and owners before issuing a command. */
static int
mi9_keys_open(void)
{
	uint64_t id;
	if (mi9_keys_load(MI9_KEYS_CORE) != 0x50000000 ||
	    (mi9_keys_load(MI9_KEYS_CORE + 4) & 0x7ff) != 512 ||
	    mi9_keys_load(MI9_KEYS_CORE + 0x900 + 4 * MI9_KEYS_PON) != 0x01000800 ||
	    mi9_keys_load(MI9_KEYS_CORE + 0x900 + 4 * MI9_KEYS_GPIO6) != 0x0100c500 ||
	    (mi9_keys_load(MI9_KEYS_CNFG + 0x700 + 4 * MI9_KEYS_PON) & 7) != 0 ||
	    (mi9_keys_load(MI9_KEYS_CNFG + 0x700 + 4 * MI9_KEYS_GPIO6) & 7) != 0)
		return 0;

	return mi9_keys_transfer(MI9_KEYS_PON, MI9_KEYS_ID, &id) && (id & 0xffff) == 0x0401 &&
	    mi9_keys_transfer(MI9_KEYS_GPIO6, MI9_KEYS_ID, &id) && (id & 0xffff) == 0x1110;
}

/* Call only after mi9_keys_open() succeeds. Return held bits or -1 on
 * transfer error. The caller handles debounce and keys held at entry. */
static int
mi9_keys_read(void)
{
	uint64_t pon, config, gpio;
	if (!mi9_keys_transfer(MI9_KEYS_PON, MI9_KEYS_LEVEL, &pon) || (pon & 0xff) == 0xff ||
	    !mi9_keys_transfer(MI9_KEYS_GPIO6, MI9_KEYS_CONFIG, &config) || config == ~0ull)
		return -1;
	int held = (pon & 1 ? 1 : 0) | (pon & 2 ? 4 : 0);

	/* Some loaders leave GPIO6 floating. Check mode (0x40), pull (0x42)
	 * and enable (0x46) each time. If unsuitable keep Power and Vol-. */
	if ((config & 3) || ((config >> 16) & 7) >= 4 || !((config >> 48) & 0x80))
		return held;
	if (!mi9_keys_transfer(MI9_KEYS_GPIO6, MI9_KEYS_LEVEL, &gpio) || (gpio & 0xff) == 0xff)
		return -1;
	return held | (gpio & 1 ? 0 : 2);  /* active low */
}
#endif
