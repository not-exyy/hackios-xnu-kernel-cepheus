/* SPDX-License-Identifier: APSL-2.0
 * Cepheus GMU kernel address space. The 39-bit, 4 KiB stage-1 format and
 * privileged normal noncacheable pages match HakiOS's SMMUv2 setup.
 */
#ifndef CEPHEUS_VAYU_GMU_MEMORY_RX2_H
#define CEPHEUS_VAYU_GMU_MEMORY_RX2_H

enum {
	V640_GMU_PAGE = 0x1000, V640_GMU_TABLE_ENTRIES = 512,
	V640_GMU_ICACHE = 0x4000, V640_GMU_DCACHE = 0x44000, V640_GMU_CACHE_BYTES = 0x3c000,
	V640_GMU_DUMMY = 0x60000000, V640_GMU_LOG = 0x60002000, V640_GMU_LOG_BYTES = 0x4000,
	V640_GMU_MODE_TABLE = 3, V640_GMU_MODE_PAGE = 0xe03,
};

struct v640_gmu_memory {
	uint64_t root[V640_GMU_TABLE_ENTRIES];
	uint64_t low_directory[V640_GMU_TABLE_ENTRIES], high_directory[V640_GMU_TABLE_ENTRIES];
	uint64_t low_pages[V640_GMU_TABLE_ENTRIES], high_pages[V640_GMU_TABLE_ENTRIES];
	uint8_t icache[V640_GMU_CACHE_BYTES], dcache[V640_GMU_CACHE_BYTES];
	uint8_t dummy[V640_GMU_PAGE], log[V640_GMU_LOG_BYTES], hfi[A640_HFI_BYTES];
};

struct v640_gmu_region {
	uint32_t iova, bytes;
	size_t offset;
};
#define V640_GMU_REGION(member, address) { address, sizeof(((struct v640_gmu_memory *)0)->member), 	__builtin_offsetof(struct v640_gmu_memory, member) }
static const struct v640_gmu_region v640_gmu_regions[] = {
	V640_GMU_REGION(icache, V640_GMU_ICACHE), V640_GMU_REGION(dcache, V640_GMU_DCACHE),
	V640_GMU_REGION(dummy, V640_GMU_DUMMY), V640_GMU_REGION(log, V640_GMU_LOG),
	V640_GMU_REGION(hfi, A640_HFI_ADDRESS),
};
#undef V640_GMU_REGION

enum { V640_GMU_REGION_COUNT = sizeof(v640_gmu_regions) / sizeof(v640_gmu_regions[0]) };
_Static_assert(sizeof(struct v640_gmu_memory) == 134u * V640_GMU_PAGE, "GMU allocation size");
_Static_assert(__builtin_offsetof(struct v640_gmu_memory, icache) == 5u * V640_GMU_PAGE, "GMU table size");

static bool
v640_gmu_build_tables(struct v640_gmu_memory *m, uint64_t physical)
{
	if (!m || !physical || (physical & (V640_GMU_PAGE - 1)) ||
	    physical > (1ULL << 36) - sizeof(*m))
		return false;
	memset(m, 0, sizeof(*m));

	m->root[0] = (physical + V640_GMU_PAGE) | V640_GMU_MODE_TABLE;
	m->root[1] = (physical + 2 * V640_GMU_PAGE) | V640_GMU_MODE_TABLE;
	m->low_directory[0] = (physical + 3 * V640_GMU_PAGE) | V640_GMU_MODE_TABLE;
	m->high_directory[0x100] = (physical + 4 * V640_GMU_PAGE) | V640_GMU_MODE_TABLE;
	for (unsigned i = 0; i < V640_GMU_REGION_COUNT; ++i) {
		const struct v640_gmu_region *region = &v640_gmu_regions[i];
		uint64_t *pages = region->iova >> 30 ? m->high_pages : m->low_pages;
		unsigned page = (region->iova >> 12) & 0x1ff;
		for (unsigned at = 0; at < region->bytes; at += V640_GMU_PAGE)
			pages[page++] = (physical + region->offset + at) | V640_GMU_MODE_PAGE;
	}
	return true;
}

#endif
