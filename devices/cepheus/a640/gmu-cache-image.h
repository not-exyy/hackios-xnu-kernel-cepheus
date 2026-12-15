/* SPDX-License-Identifier: APSL-2.0
 * Include after adreno640_firmware.h. The output belongs to the caller and
 * contains CPU-side images only. No formatted bytes are submitted to a GMU.
 */
#ifndef CEPHEUS_A640_GMU_CACHE_IMAGE_H
#define CEPHEUS_A640_GMU_CACHE_IMAGE_H

#define A640_GMU_ICACHE_IOVA 0x4000u
#define A640_GMU_DCACHE_IOVA 0x44000u
#define A640_GMU_CACHE_BYTES 0x3c000u

struct a640_gmu_cache_image {
	uint8_t icache[A640_GMU_CACHE_BYTES];
	uint8_t dcache[A640_GMU_CACHE_BYTES];
};

/* The destination must be private writable RAM, normally heap-allocated.
 * The firmware must remain immutable until return. A rejected input leaves
 * the destination intact. IOVAs refer to the GMU kernel domain only. */
static inline bool
a640_gmu_stage_caches(struct a640_file fw, struct a640_gmu_cache_image *out)
{
	if (!out || !fw.data || fw.size != a640_stock[A640_GMU].size)
		return false;
	uintptr_t src = (uintptr_t)fw.data, dst = (uintptr_t)out;
	if ((src >= dst && src - dst < sizeof(*out)) ||
	    (dst >= src && dst - src < fw.size))
		return false;

	SHA256_CTX ctx;
	uint8_t digest[32];
	SHA256_Init(&ctx);
	SHA256_Update(&ctx, fw.data, fw.size);
	SHA256_Final(digest, &ctx);
	struct a640_gmu_info info;
	if (memcmp(digest, a640_stock[A640_GMU].sha256, sizeof(digest)) ||
	    !a640_gmu_layout(fw, &info))
		return false;

	memset(out, 0, sizeof(*out));
	for (size_t offset = 0; offset < fw.size; ) {
		uint32_t addr = a640_le32(fw.data + offset);
		uint32_t len = a640_le32(fw.data + offset + 4);
		offset += 16;
		/* a640_gmu_layout checked that each complete block fits in one
		 * bank. The TCM blocks are local to the GMU, outside this image. */
		if (addr >= A640_GMU_DCACHE_IOVA)
			memcpy(out->dcache + (addr - A640_GMU_DCACHE_IOVA), fw.data + offset, len);
		else if (addr >= A640_GMU_ICACHE_IOVA && addr < 0x40000u)
			memcpy(out->icache + (addr - A640_GMU_ICACHE_IOVA), fw.data + offset, len);
		offset += len;
	}
	return true;
}
#endif
