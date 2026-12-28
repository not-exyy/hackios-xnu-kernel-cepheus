/* Private, detached SM8150 Stage-1 table for the initial Venus HFI UC region.
 * Same 39-bit TCR, 36-bit output and MAIR0 as the camera. Never install a
 * detached table or reuse any page until the SMMU owner has quiesced DMA.
 * Both allocations must be separately owned, wired and disjoint. The caller
 * supplies a stable physical resolver. No register or cache operations here. */
#ifndef CEPHEUS_VENUS_UC_H
#define CEPHEUS_VENUS_UC_H
#include <stdint.h>

#define VENUS_UC_TABLE_BYTES 16384u
typedef uint64_t (*venus_uc_phys)(uintptr_t va);

static int
venus_uc_pa_valid(uint64_t pa)
{
	return pa && !(pa & 4095) && pa < (1ull << 36) &&
	    (pa < 0x97600000u || pa >= 0x97b00000u);
}

/* Cover exactly the 3 MiB UC region at the first DT-authorized IOVA.
 * Map no gaps, driver state, PIL, or other buffer. Only use fresh tables.
 * Return the number of mapped 4K pages, or zero. On failure discard tables. */
static unsigned
venus_uc_build(uint64_t *table, uint8_t *uc, venus_uc_phys resolve)
{
	_Static_assert(VENUS_IOVA_FIRST == 0x25800000 && VENUS_HFI_SHARED_BYTES == 0x300000,
	    "Review layout against the Mi 9 DT");
	uintptr_t t = (uintptr_t)table, u = (uintptr_t)uc;
	if (!t || !u || !resolve || ((t | u) & 4095) || t > UINTPTR_MAX - VENUS_UC_TABLE_BYTES ||
	    u > UINTPTR_MAX - VENUS_HFI_SHARED_BYTES ||
	    (t < u + VENUS_HFI_SHARED_BYTES && u < t + VENUS_UC_TABLE_BYTES)) return 0;
	uint64_t pa[4];
	for (unsigned i = 0; i < VENUS_UC_TABLE_BYTES / 8; i++) if (table[i]) return 0;
	for (unsigned i = 0; i < 4; i++) {
		pa[i] = resolve(t + 4096u * i);
		if (!venus_uc_pa_valid(pa[i])) return 0;
		for (unsigned j = 0; j < i; j++) if (pa[j] == pa[i]) return 0;
	}
	/* AttrIdx 0, outer shareable, access flag, nG, RW, PXN and UXN. */
	const uint64_t attr = 3ull | (1ull << 6) | (2ull << 8) | (3ull << 10) | (3ull << 53);
	const unsigned n = VENUS_HFI_SHARED_BYTES >> 12;
	for (unsigned i = 0; i < n; i++) {
		uint64_t page = resolve(u + 4096u * i);
		if (!venus_uc_pa_valid(page)) return 0;
		for (unsigned j = 0; j < 4; j++) if (page == pa[j]) return 0;
		for (unsigned j = 0; j < i; j++) if (table[1024 + j] == (page | attr)) return 0;
		table[1024 + i] = page | attr;
	}
	table[512 + ((VENUS_IOVA_FIRST >> 21) & 511)] = pa[2] | 3;
	table[513 + ((VENUS_IOVA_FIRST >> 21) & 511)] = pa[3] | 3;
	table[VENUS_IOVA_FIRST >> 30] = pa[1] | 3;
	return n;
}
#endif
