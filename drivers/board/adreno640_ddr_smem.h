/* SPDX-License-Identifier: APSL-2.0
 * Public SMEM IDs from Qualcomm include/soc/qcom/smem.h. Check only global
 * allocation metadata for 473/474. Item 604 uses the candidate SDM670 v1 ABI. */
#ifndef HAKIOS_ADRENO640_DDR_SMEM_H
#define HAKIOS_ADRENO640_DDR_SMEM_H

#include "smem.h"

struct ddr_smem_item { bool present; uint32_t bytes, offset; };

/* Refuse to infer absence from a partial or concurrently changing directory.
 * Scanning from the bottom and top mirrors the shared SMEM reader. */
static bool
adreno640_ddr_directory(const struct hakios_smem *area, struct ddr_smem_item items[3])
{
	uint32_t line = 0, size = 0;
	uint32_t part = hakios_smem_partition(area, SMEM_GLOBAL, SMEM_GLOBAL, &line, &size);
	struct smem_partition start, finish;
	if (!part || !hakios_smem_peek(area, part, &start, sizeof(start)) ||
	    memcmp(start.magic, "$PRT", 4) || start.host0 != SMEM_GLOBAL || start.host1 != SMEM_GLOBAL ||
	    start.size != size || start.free_uncached < sizeof(start) || start.free_uncached > start.free_cached ||
	    start.free_cached > size) return false;

	struct ddr_smem_item result[3] = { 0 };
	for (unsigned cached = 0; cached < 2; cached++) {
		uint32_t at = cached ? size : (uint32_t)sizeof(start);
		uint32_t end = cached ? start.free_cached : start.free_uncached;
		uint32_t step = sizeof(struct smem_entry);
		if (cached && at != end) {
			if (!line || (line & (line - 1)) || line > size) return false;
			step = (step + line - 1) & ~(line - 1);
		}
		while (at != end) {
			uint32_t remaining = cached ? at - end : end - at;
			if (remaining < step) return false;
			struct smem_entry e;
			uint32_t header = cached ? at - step : at;
			if (!hakios_smem_peek(area, (uint64_t)part + header, &e, sizeof(e)) ||
			    e.canary != SMEM_CANARY || e.padding_data > e.size) return false;
			uint32_t padding = cached ? 0 : e.padding_header;
			if (padding > remaining - step || e.size > remaining - step - padding) return false;
			if (e.item == 474 || e.item == 473 || e.item == 604) {
				struct ddr_smem_item *item = &result[e.item == 604 ? 2 : e.item == 473];
				if (item->present) return false;
				item->present = true;
				item->bytes = e.size - e.padding_data;
				item->offset = part + (cached ? header - e.size : header + step + padding);
			}
			uint32_t used = step + padding + e.size;
			at = cached ? at - used : at + used;
		}
	}
	if (!hakios_smem_peek(area, part, &finish, sizeof(finish)) ||
	    memcmp(&start, &finish, sizeof(start))) return false;
	items[0] = result[0];
	items[1] = result[1];
	items[2] = result[2];
	return true;
}

struct ddr_aop_header {
	uint16_t major, minor;
	struct { uint16_t bytes, offset; } table[4];
};
_Static_assert(sizeof(struct ddr_aop_header) == 20, "DDR AOP candidate header ABI");

static bool
adreno640_ddr_layout(const struct ddr_aop_header *h, uint32_t bytes)
{
	if (h->major != 1 || h->minor || h->table[0].bytes != 13 * 40 ||
	    h->table[1].bytes != 8 * 40 || ((h->table[0].offset | h->table[1].offset) & 3)) return false;
	for (unsigned i = 0; i < 4; i++) {
		uint32_t from = h->table[i].offset, count = h->table[i].bytes;
		if (!count) continue;
		if (from < sizeof(*h) || from > bytes || count > bytes - from) return false;
		for (unsigned j = 0; j < i; j++) {
			uint32_t other = h->table[j].offset, n = h->table[j].bytes;
			if (n && from < other + n && other < from + count) return false;
		}
	}
	return true;
}

/* IEEE reflected CRC32, same initialization and final complement as zlib. */
static bool
adreno640_ddr_crc(const struct hakios_smem *area, uint32_t at, uint32_t bytes, uint32_t *out)
{
	uint32_t crc = ~0u;
	for (uint32_t n = 0; n < bytes; n += 40) {
		uint8_t row[40];
		if (bytes - n < sizeof(row) || !hakios_smem_peek(area, (uint64_t)at + n, row, sizeof(row))) return false;
		for (unsigned i = 0; i < sizeof(row); i++) {
			crc ^= row[i];
			for (unsigned b = 0; b < 8; b++) crc = (crc >> 1) ^ ((0u - (crc & 1)) & 0xedb88320u);
		}
	}
	*out = ~crc;
	return true;
}

/* Only the first two descriptors have evidence for the SM8150 v1.1
 * variant. Bytes 12..23 and the tail after SHUB are outside this comparison. */
enum { DDR_PREFIX_BYTES = 12 };
static bool
adreno640_ddr_header(const struct hakios_smem *area, const struct ddr_smem_item *item, struct ddr_aop_header *h)
{
	*h = (struct ddr_aop_header){ 0 };
	if (item->bytes < sizeof(*h) || !hakios_smem_peek(area, item->offset, h, DDR_PREFIX_BYTES)) return false;
	if (h->major == 1 && h->minor == 0)
		return hakios_smem_peek(area, item->offset + DDR_PREFIX_BYTES, (uint8_t *)h + DDR_PREFIX_BYTES,
		    sizeof(*h) - DDR_PREFIX_BYTES);
	return true;
}

static bool
adreno640_ddr_fingerprints(const struct hakios_smem *area, const struct ddr_smem_item *item,
    const struct ddr_aop_header *h, bool allow_v11, uint32_t hashes[2])
{
	bool observed_v11 = allow_v11 && item->bytes == 1033 && h->major == 1 && h->minor == 1 &&
	    h->table[0].offset == 24 && h->table[0].bytes == 520 &&
	    h->table[1].offset == 544 && h->table[1].bytes == 320;
	if (!observed_v11 && !adreno640_ddr_layout(h, item->bytes)) return false;
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < 2; i++) {
			uint32_t crc;
			if (!adreno640_ddr_crc(area, item->offset + h->table[i].offset, h->table[i].bytes, &crc) ||
			    (pass && hashes[i] != crc)) return false;
			hashes[i] = crc;
		}
	}
	struct ddr_aop_header after;
	return adreno640_ddr_header(area, item, &after) &&
	    !memcmp(h, &after, observed_v11 ? DDR_PREFIX_BYTES : sizeof(after));
}

#endif
