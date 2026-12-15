#ifndef HAKIOS_ADRENO640_SOCINFO_H
#define HAKIOS_ADRENO640_SOCINFO_H

#include "smem.h"
#include "adreno640_ddr_smem.h"

/* The SM8150 DTB reserves 2 MiB for SMEM. Qualcomm publishes socinfo
 * in global item 137. The first three little-endian words are fmt, id,
 * ver (Linux v6.12 include/linux/soc/qcom/socinfo.h). Only read them.
 * Linux and Xiaomi distinguish msm-id <339 0x10000> from <339 0x20000>. */
static bool
adreno640_socinfo(void)
{
	const vm_size_t length = 0x200000;
	const vm_offset_t base = ml_io_map_unmappable(0x86000000, length, VM_WIMG_IO);
	if (!base) {
		printf("adreno: could not map cepheus SMEM\n");
		return false;
	}
	const struct hakios_smem area = { (const volatile uint8_t *)base, length };
	uint32_t info[3], size = 0;
	uint32_t off = hakios_smem_item(&area, SMEM_GLOBAL, SMEM_GLOBAL, 137, &size);
	bool read = off && size >= sizeof(info) && hakios_smem_peek(&area, off, info, sizeof(info));
	ml_io_unmap(base, length);
	if (!read) {
		printf("adreno: firmware SMEM global socinfo (item 137) missing or truncated\n");
		return false;
	}
	printf("adreno: SMEM socinfo: format %#x, SoC %#x, revision %u.%u\n",
	    info[0], info[1], info[2] >> 16, info[2] & 0xffff);
	if (!info[0] || info[0] > 0xffff || info[1] != 0x153 || (info[2] >> 16) != 2) {
		printf("adreno: SMEM does not identify the SM8150 v2 board profile\n");
		return false;
	}
	return true;
}
static void
adreno640_ddr_smem(bool allow_v11)
{
	const vm_size_t length = 0x200000;
	const vm_offset_t base = ml_io_map_unmappable(0x86000000, length, VM_WIMG_IO);
	struct ddr_smem_item items[3];
	struct ddr_aop_header h;
	uint32_t crc[2];
	bool complete = false, header = false, checked = false;
	if (base) {
		const struct hakios_smem area = { (const volatile uint8_t *)base, length };
		complete = adreno640_ddr_directory(&area, items);
		if (complete && items[2].present && items[2].bytes >= sizeof(h)) {
			header = adreno640_ddr_header(&area, &items[2], &h);
			checked = header && adreno640_ddr_fingerprints(&area, &items[2], &h, allow_v11, crc);
		}
		ml_io_unmap(base, length);
	}
	if (!complete) {
		printf("adreno: DDR SMEM global directory unavailable or incomplete\n");
		return;
	}
	printf("adreno: DDR SMEM global 474 CLOCK_INFO present=%u bytes=%u\n",
	    (unsigned)items[0].present, items[0].bytes);
	printf("adreno: DDR SMEM global 473 CPR_CONFIG present=%u bytes=%u\n",
	    (unsigned)items[1].present, items[1].bytes);
	printf("adreno: DDR SMEM global 604 DDR_AOP present=%u bytes=%u\n",
	    (unsigned)items[2].present, items[2].bytes);
	if (header)
		printf("adreno: DDR SMEM 604 candidate version=%u.%u MC bytes=%u offset=%u SHUB bytes=%u offset=%u\n",
		    (unsigned)h.major, (unsigned)h.minor, (unsigned)h.table[0].bytes, (unsigned)h.table[0].offset,
		    (unsigned)h.table[1].bytes, (unsigned)h.table[1].offset);
	if (checked)
		printf("adreno: DDR SMEM 604 verified spans CRC32 MC=%08x SHUB=%08x\n", crc[0], crc[1]);
}
/* Published firmware identity only. Linux qcom/socinfo.c defines global
 * item 469 as 32 records of 128 bytes, with RPM in slot 3. */
static void
adreno640_rpm_version(void)
{
	const vm_size_t length = 0x200000;
	const vm_offset_t base = ml_io_map_unmappable(0x86000000, length, VM_WIMG_IO);
	if (!base) {
		printf("adreno: SMEM RPM image version unavailable (mapping)\n");
		return;
	}
	const struct hakios_smem area = { (const volatile uint8_t *)base, length };
	uint32_t size = 0;
	uint32_t offset = hakios_smem_item(&area, SMEM_GLOBAL, SMEM_GLOBAL, 469, &size);
	char name[76] = { 0 };
	bool found = offset && size == 4096 &&
	    hakios_smem_peek(&area, (uint64_t)offset + 3 * 128, name, sizeof(name) - 1);
	ml_io_unmap(base, length);
	for (unsigned i = 0; i < sizeof(name) - 1 && name[i]; i++) {
		if (name[i] < ' ' || name[i] > '~') {
			found = false;
			break;
		}
	}
	if (found && name[0])
		printf("adreno: SMEM RPM image name: %s\n", name);
	else
		printf("adreno: SMEM RPM image version unavailable (item size %u)\n", size);
}
#endif
