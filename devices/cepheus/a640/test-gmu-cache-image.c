/* SPDX-License-Identifier: MIT
 * Reuse the firmware workbench's actual parser, crypto implementation,
 * RAM-disk fixtures and SCM mocks. Its original main remains independent. */
#define main firmware_workbench_main
#include "../../../workbench/adreno640_firmware_test.c"
#undef main
#include "gmu-cache-image.h"

static void
expect_digest(const uint8_t *data, size_t len, const char *hex)
{
	SHA256_CTX ctx;
	uint8_t digest[32];
	char text[65];
	SHA256_Init(&ctx);
	SHA256_Update(&ctx, data, len);
	SHA256_Final(digest, &ctx);
	for (size_t i = 0; i < sizeof(digest); i++)
		snprintf(text + 2 * i, 3, "%02x", digest[i]);
	assert(!strcmp(text, hex));
}

int
main(int argc, char **argv)
{
	assert(argc == 2);
	load_files(argv[1]);
	struct a640_file fw = blobs[A640_GMU];
	struct a640_gmu_cache_image *image = malloc(sizeof(*image));
	struct a640_gmu_cache_image *previous = malloc(sizeof(*previous));
	assert(image && previous);
	memset(image, 0xaa, sizeof(*image));
	assert(a640_gmu_stage_caches(fw, image));
	expect_digest(image->icache, sizeof(image->icache),
	    "4a67e147743be0b581045a4ac211c30029d1a48854ee7ef208ce4bbc6b2ca13f");
	expect_digest(image->dcache, sizeof(image->dcache),
	    "85178a587347879ab7a1f1b379a6b8049704f19b9369b28ac441eef91df518c2");
	assert(!memcmp(image->icache, fw.data + 0x3a6c, 0x3a58));
	assert(!memcmp(image->dcache + 0x13000, fw.data + 0x9028, 0x308));

	*previous = *image;
	((uint8_t *)fw.data)[0x74d4] ^= 1;  /* damage in local DTCM payload */
	assert(!a640_gmu_stage_caches(fw, image));
	((uint8_t *)fw.data)[0x74d4] ^= 1;
	assert(!a640_gmu_stage_caches((struct a640_file){fw.data, fw.size - 1}, image));
	assert(!a640_gmu_stage_caches((struct a640_file){NULL, fw.size}, image));
	assert(!a640_gmu_stage_caches(fw, NULL));
	assert(!memcmp(image, previous, sizeof(*image)));
	memcpy(image->dcache, fw.data, fw.size);
	*previous = *image;
	assert(!a640_gmu_stage_caches((struct a640_file){image->dcache, fw.size}, image));
	assert(!memcmp(image, previous, sizeof(*image)));
	assert(!queried && !peripheral_calls);
	free(previous);
	free(image);
	for (unsigned i = 0; i < A640_FILE_COUNT; i++)
		free((void *)(blobs[i].data - 1));
	puts("PASS: stock GMU cache images, both hashes, TCM isolation, input rejection and zero hardware calls");
	return 0;
}
