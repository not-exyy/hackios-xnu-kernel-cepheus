/* SPDX-License-Identifier: APSL-2.0 */
#include "adreno640_vayu_hfi.h"
#include "vayu-gmu-memory-rx2.h"
#include "vayu-gmu-image.h"

static bool
v640_gmu_darwin_crc(uint32_t *checksum)
{
	if (gpt_darwin_read(0, 0, V640_GMU_PAGE) || memcmp(block_buffer + 32, "NXSB", 4))
		return false;
	*checksum = block_gpt_crc32(block_buffer, V640_GMU_PAGE);
	return true;
}

static bool
v640_gmu_prepare_memory(struct v640_smmu_report *r, uint64_t page)
{
	struct v640_gmu_memory *m = (struct v640_gmu_memory *)(uintptr_t)page;
	if (!v640_gmu_build_tables(m, page))
		return false;
	memcpy(m->icache, v640_gmu_fw_3, sizeof(v640_gmu_fw_3));
	memcpy(m->dcache + (0x57000 - V640_GMU_DCACHE), v640_gmu_fw_6, sizeof(v640_gmu_fw_6));
	if (!a640_vayu_hfi_page(m->hfi, sizeof(m->hfi)))
		return false;
	clean_dcache(page, page + sizeof(*m));
	r->gmu_memory.phase = 1;
	r->gmu_memory.pages = sizeof(*m) / V640_GMU_PAGE;
	return v640_gmu_darwin_crc(&r->gmu_memory.ufs_before);
}

static bool
v640_gmu_inspect_memory(struct v640_smmu_report *r, uint64_t page)
{
	const struct v640_gmu_memory *m = (const struct v640_gmu_memory *)(uintptr_t)page;
	flush_dcache(page, page + sizeof(*m));
	r->gmu_memory.table_crc = block_gpt_crc32((const uint8_t *)m, 5 * V640_GMU_PAGE);
	for (unsigned i = 0; i < V640_GMU_REGION_COUNT; ++i) {
		const struct v640_gmu_region *region = &v640_gmu_regions[i];
		r->gmu_memory.region_crc[i] = block_gpt_crc32((const uint8_t *)m + region->offset, region->bytes);
	}
	if (!v640_gmu_darwin_crc(&r->gmu_memory.ufs_while) || r->gmu_memory.ufs_while != r->gmu_memory.ufs_before)
		return false;
	r->gmu_memory.phase = 2;
	return true;
}
