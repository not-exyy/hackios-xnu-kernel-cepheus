/* Run with a directory produced by devices/cepheus/a640-stock.py. Nothing is written to the inputs. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#define SHA256_CTX CC_SHA256_CTX
#define SHA256_Init CC_SHA256_Init
#define SHA256_Update CC_SHA256_Update
#define SHA256_Final CC_SHA256_Final
#else
#include <openssl/sha.h>
#endif

/* Use the same call numbers as the production translation unit. The mock below
 * rejects any call that could change PAS state, including calls to other IDs. */
#define FAKEKERNEL_H
#define NSEC_PER_MSEC 1000000u
extern void delay_for_interval(uint32_t, uint32_t);
#include "../drivers/board/scm.h"
static int mock_scm(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);
#define hakios_scm_call mock_scm
#define ADRENO640_FIRMWARE_HOST_TEST
#include "../drivers/board/adreno640_firmware.h"

static struct a640_file blobs[A640_FILE_COUNT];
static int missing = -1, other_disk = -1, short_file = -1;
static unsigned queried, peripheral_calls;
static uint64_t unsupported;
static bool force32, query_error;

static int
mock_scm(uint64_t fn, uint64_t args, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	assert(args == 1 && !second && !third);
	*answer = 1;
	if (fn == 0xc2000601 || fn == 0x82000601) {
		assert(first == 0x02000601);
		if (force32 && fn == 0xc2000601) {
			return -1;
		}
		return 0;
	}
	if (fn == (force32 ? 0x02000601 : 0x42000601)) {
		/* Linux PIL INIT_IMAGE/MEM_SETUP/AUTH_AND_RESET/SHUTDOWN/IS_SUPPORTED */
		static const uint32_t queries[] = {0x02000201, 0x02000202, 0x02000205, 0x02000206, 0x02000207};
		assert(queried < sizeof(queries) / sizeof(queries[0]) && first == queries[queried++]);
		*answer = first != unsupported;
		return 0;
	}
	assert(fn == (force32 ? 0x02000207 : 0x42000207) && first == 13);
	peripheral_calls++;
	return query_error ? -1 : 0;
}

const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk)
{
	assert(!strcmp(dir, "fw/a640"));
	for (int i = 0; i < A640_FILE_COUNT; i++) {
		if (!strcmp(name, a640_stock[i].name) && i != missing) {
			*size = blobs[i].size - (i == short_file);
			*disk = i == other_disk ? 0 : 1;
			return blobs[i].data;
		}
	}
	return NULL;
}

static void
load_files(const char *directory)
{
	for (unsigned i = 0; i < A640_FILE_COUNT; i++) {
		char path[2048];
		int n = snprintf(path, sizeof(path), "%s/%s", directory, a640_stock[i].name);
		assert(n > 0 && (size_t)n < sizeof(path));
		FILE *f = fopen(path, "rb");
		assert(f);
		size_t size = a640_stock[i].size;
		/* Exercise unaligned reads on every file. */
		uint8_t *p = malloc(size + 1);
		assert(p && fread(p + 1, 1, size, f) == size && fgetc(f) == EOF);
		assert(fclose(f) == 0);
		blobs[i] = (struct a640_file){ p + 1, size };
	}
}

static void
check_gmu(void)
{
	struct a640_gmu_info info = { 0 };
	struct a640_file gmu = blobs[A640_GMU];
	assert(a640_gmu_layout(gmu, &info));
	assert(info.blocks == 7 && info.version == 0x20000105);
	for (size_t n = 0; n < gmu.size; n++) {
		/* Only a prefix ending exactly at a complete block may parse. */
		if (a640_gmu_layout((struct a640_file){gmu.data, n}, &info)) {
			assert(n >= 16 && info.bytes[0] + info.bytes[1] + info.bytes[2] +
			    info.bytes[3] + info.blocks * 16 == n);
		}
	}
	uint8_t *addr = (uint8_t *)gmu.data;
	uint8_t saved[8];
	memcpy(saved, addr, sizeof(saved));
	static const uint8_t invalid[][8] = {
		{0xfc,0x3f,0,0, 8,0,0,0}, /* spans ITCM and I-cache */
		{0xfc,0xff,7,0, 8,0,0,0}, /* extends beyond D-cache */
		{0xfc,0xff,0xff,0xff, 8,0,0,0}, /* wrapping range */
		{0,0,0,0, 0,0,0,0}, {1,0,0,0, 4,0,0,0}, {0,0,0,0, 3,0,0,0},
	};
	for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		memcpy(addr, invalid[i], 8);
		assert(!a640_gmu_layout(gmu, &info));
	}
	memcpy(addr, saved, sizeof(saved));
	/* Second block now overlaps the first one. */
	memcpy(saved, addr + 64, 4);
	memset(addr + 64, 0, 4);
	assert(!a640_gmu_layout(gmu, &info));
	memcpy(addr + 64, saved, 4);
}

static void
check_zap(void)
{
	uint32_t load = 0;
	assert(a640_zap_layout(blobs, &load) && load == 1968);
	for (unsigned i = A640_B00; i <= A640_MDT; i++) {
		struct a640_file shortened[A640_FILE_COUNT];
		memcpy(shortened, blobs, sizeof(shortened));
		shortened[i].size--;
		assert(!a640_zap_layout(shortened, &load));
	}
	/* Change all copies of the ELF header together so range checks see the
	 * malformed PT_LOAD instead of stopping at the first byte comparison. */
	size_t off = 52 + 2 * 32 + 4;
	for (unsigned i = 0; i < 3; i++) {
		const int files[] = { A640_B00, A640_ELF, A640_MDT };
		uint8_t *p = (uint8_t *)blobs[files[i]].data + off;
		memset(p, 255, 4);
	}
	assert(!a640_zap_layout(blobs, &load));
	for (unsigned i = 0; i < 3; i++) {
		const int files[] = { A640_B00, A640_ELF, A640_MDT };
		memcpy((uint8_t *)blobs[files[i]].data + off, "\0\x30\0\0", 4);
	}
}

static void
check_queries(void)
{
	for (unsigned n = 0; n < 5; n++) {
		force32 = n == 1;
		unsupported = n == 2 ? 0x02000207 : n == 3 ? 0x02000205 : 0;
		query_error = n == 4;
		queried = peripheral_calls = 0;
		assert(adreno640_probe_pas_caps() == (n < 2));
		assert(queried == 5 && peripheral_calls == (n != 2));
	}
}

int
main(int argc, char **argv)
{
	assert(argc <= 2);
	check_queries();
	if (argc == 1) {
		puts("A640 firmware checks: PAS capability tests passed; stock files are optional (A640_FIRMWARE).");
		return 0;
	}
	load_files(argv[1]);
	assert(adreno640_inspect_firmware());
	for (int i = 0; i < A640_FILE_COUNT; i++) {
		missing = i;
		assert(!adreno640_inspect_firmware());
		missing = -1;
		short_file = i;
		assert(!adreno640_inspect_firmware());
		short_file = -1;
		other_disk = i;
		assert(!adreno640_inspect_firmware());
		other_disk = -1;
		uint8_t *last = (uint8_t *)blobs[i].data + blobs[i].size - 1;
		*last ^= 1;
		assert(!adreno640_inspect_firmware());
		*last ^= 1;
	}
	uint32_t version = 0;
	assert(!a640_sqe_version((struct a640_file){blobs[A640_SQE].data, 4}, &version));
	assert(!a640_sqe_version((struct a640_file){blobs[A640_SQE].data, 9}, &version));
	check_gmu();
	check_zap();
	assert(adreno640_inspect_firmware());
	for (unsigned i = 0; i < A640_FILE_COUNT; i++) {
		free((void *)(blobs[i].data - 1));
	}
	puts("PASS: A640 stock files, malformed ranges, ZAP segments, hashes, RAM-disk provenance and PAS capability calls");
	return 0;
}
