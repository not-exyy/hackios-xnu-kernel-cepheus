/* Read-only inspection of Xiaomi's cepheus V12.5.1.0.RFAMIXM firmware.
 * The byte counts and SHA-256 values are from devices/cepheus/a640-stock.json.
 * No device pointer or DMA address is produced by the parsers. */
#ifndef HAKIOS_ADRENO640_FIRMWARE_H
#define HAKIOS_ADRENO640_FIRMWARE_H

#ifndef ADRENO640_FIRMWARE_HOST_TEST
#include <libkern/crypto/sha2.h>
#endif

extern const uint8_t *hakios_image_file(const char *, const char *, uint64_t *, int *);

struct a640_file {
	const uint8_t *data;
	size_t size;
};

static uint32_t
a640_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
a640_sqe_version(struct a640_file sqe, uint32_t *version)
{
	if (sqe.size < 8 || sqe.size % 4 || a640_le32(sqe.data) != 0) {
		return false;
	}
	*version = a640_le32(sqe.data + 4); /* MiCode adreno_a6xx.c, _load_firmware */
	return true;
}

struct a640_gmu_info {
	uint32_t version, blocks, bytes[4]; /* ITCM, I-cache, DTCM, D-cache */
};

/* Linux a6xx_gmu.c, a6xx_gmu_memory_probe() and a6xx_gmu_fw_load().
 * The selected stock image has increasing, nonempty word-aligned blocks. */
static bool
a640_gmu_layout(struct a640_file file, struct a640_gmu_info *out)
{
	static const uint32_t end[] = { 0x4000, 0x40000, 0x44000, 0x80000 };
	struct a640_gmu_info info = { 0 };
	uint32_t previous_end = 0;
	for (size_t offset = 0; offset < file.size; ) {
		if (file.size - offset < 16) {
			return false;
		}
		uint32_t addr = a640_le32(file.data + offset);
		uint32_t len = a640_le32(file.data + offset + 4);
		offset += 16;
		unsigned int region = 0;
		while (region < 4 && addr >= end[region]) {
			region++;
		}
		if (!len || ((addr | len) & 3) || addr < previous_end || region == 4 ||
		    len > end[region] - addr || len > file.size - offset) {
			return false;
		}
		previous_end = addr + len;
		if (addr <= 0x43fe0 && previous_end >= 0x43fe4) {
			info.version = a640_le32(file.data + offset + (0x43fe0 - addr));
		}
		info.bytes[region] += len;
		info.blocks++;
		offset += len;
	}
	if (!info.version || !info.bytes[0] || !info.bytes[1] || !info.bytes[2] || !info.bytes[3]) {
		return false;
	}
	*out = info;
	return true;
}

enum a640_stock_file { A640_SQE, A640_GMU, A640_B00, A640_B01, A640_B02, A640_ELF, A640_MDT, A640_FILE_COUNT };

static bool
a640_zap_layout(const struct a640_file files[A640_FILE_COUNT], uint32_t *load_bytes)
{
	const struct a640_file *elf = &files[A640_ELF], *mdt = &files[A640_MDT];
	const struct a640_file *header = &files[A640_B00], *hash = &files[A640_B01];
	/* ELF32 LE, ET_EXEC, EM_HEXAGON. The MDT packs the header and hash segment together,
	 * while program header offsets are interpreted only against the full ELF. */
	if (header->size != 148 || elf->size < header->size || mdt->size < header->size ||
	    mdt->size - header->size != hash->size || memcmp(header->data, "\177ELF\1\1\1", 7) ||
	    a640_le32(header->data + 16) != 0x00a40002 || a640_le32(header->data + 20) != 1 ||
	    a640_le32(header->data + 28) != 52 || a640_le32(header->data + 40) != (32u << 16 | 52u) ||
	    (a640_le32(header->data + 44) & 0xffff) != 3 ||
	    memcmp(mdt->data, header->data, header->size) ||
	    memcmp(mdt->data + header->size, hash->data, hash->size) ||
	    memcmp(elf->data, header->data, header->size)) {
		return false;
	}

	uint32_t previous_end = 0;
	for (unsigned i = 0; i < 3; i++) {
		const uint8_t *ph = header->data + 52 + 32 * i;
		const struct a640_file *split = &files[A640_B00 + i];
		uint32_t type = a640_le32(ph), off = a640_le32(ph + 4), len = a640_le32(ph + 16);
		uint32_t memory = a640_le32(ph + 20), flags = a640_le32(ph + 24);
		if (!len || split->size != len || off < previous_end ||
		    off > elf->size || len > elf->size - off || memcmp(elf->data + off, split->data, len)) {
			return false;
		}
		if ((i == 0 && (type != 0 || off || flags != 0x07000000)) ||
		    (i == 1 && (type != 0 || ((flags >> 24) & 7) != 2)) ||
		    (i == 2 && (type != 1 || !(flags & (1u << 27)) || len > memory || memory > 0x2000))) {
			return false;
		}
		previous_end = off + len;
	}
	*load_bytes = (uint32_t)files[A640_B02].size;
	return true;
}

static const struct {
	const char *name;
	uint32_t size;
	uint8_t sha256[32];
} a640_stock[A640_FILE_COUNT] = {
	{ "a630_sqe.fw", 32304, {
	    0xa0, 0xe1, 0xb5, 0x83, 0xf6, 0x20, 0xfa, 0xbe, 0x32, 0x72, 0x9c, 0xe3, 0x67, 0x95, 0x9d, 0x19,
	    0x60, 0x63, 0x86, 0x63, 0x24, 0x4d, 0x7d, 0x0c, 0xfc, 0x21, 0xb9, 0xa5, 0x21, 0x5a, 0x01, 0x8b } },
	{ "a640_gmu.bin", 37680, {
	    0x3f, 0xf0, 0xc0, 0x27, 0x08, 0xbb, 0xe7, 0x86, 0x41, 0xdb, 0x88, 0x7f, 0xa6, 0x2f, 0x3a, 0x7f,
	    0x93, 0x37, 0x93, 0x4d, 0x0c, 0x2c, 0xe0, 0xb9, 0x61, 0xef, 0x7c, 0x43, 0x17, 0x25, 0x91, 0xd2 } },
	{ "a640_zap.b00", 148, {
	    0xc9, 0xe3, 0x98, 0x68, 0xfb, 0x6e, 0xdc, 0xc3, 0x0f, 0xc3, 0x57, 0x46, 0x57, 0xf1, 0x0d, 0xd1,
	    0xdf, 0xe2, 0x2c, 0x9c, 0xd7, 0x9e, 0x53, 0xde, 0x21, 0x3a, 0x69, 0x70, 0x35, 0x82, 0x09, 0x1f } },
	{ "a640_zap.b01", 6712, {
	    0x49, 0x88, 0x8e, 0x29, 0x6b, 0x6e, 0x15, 0xba, 0xad, 0xda, 0xae, 0xb4, 0x0e, 0xeb, 0x13, 0x40,
	    0xc8, 0xfa, 0x1e, 0x87, 0xc2, 0x7e, 0xec, 0xc5, 0xb3, 0xb8, 0x6a, 0x7d, 0x24, 0x86, 0x59, 0x3b } },
	{ "a640_zap.b02", 1968, {
	    0xe2, 0x4a, 0x4f, 0x48, 0x3b, 0x71, 0xea, 0x19, 0x71, 0x59, 0x10, 0xf0, 0x1e, 0x1a, 0xbf, 0x94,
	    0x28, 0x07, 0x56, 0xdf, 0x73, 0x1c, 0xad, 0x05, 0xdf, 0x48, 0xfd, 0x77, 0x14, 0xe3, 0x41, 0x98 } },
	{ "a640_zap.elf", 14256, {
	    0x74, 0xa9, 0x48, 0xe8, 0x4f, 0x0a, 0xac, 0x83, 0x0b, 0x31, 0x4e, 0xd0, 0x5d, 0x26, 0x00, 0x6b,
	    0x35, 0x71, 0xc9, 0xa3, 0xf9, 0x06, 0x00, 0xc7, 0x08, 0xca, 0x76, 0xc2, 0x56, 0x12, 0x66, 0x0d } },
	{ "a640_zap.mdt", 6860, {
	    0x76, 0x47, 0x17, 0x81, 0x65, 0xd4, 0xfb, 0x23, 0xeb, 0x31, 0xe6, 0xc1, 0x3f, 0xb9, 0x37, 0x76,
	    0x8a, 0x89, 0x3b, 0xf4, 0x94, 0x87, 0x2b, 0x41, 0xd9, 0x8c, 0xb2, 0xe6, 0xf2, 0x26, 0x49, 0x8f } },
};

static bool
adreno640_inspect_firmware(void)
{
	struct a640_file files[A640_FILE_COUNT];
	struct a640_gmu_info gmu;
	uint32_t sqe, load;
	int source = -1;
	for (unsigned i = 0; i < A640_FILE_COUNT; i++) {
		uint64_t size = 0;
		int disk = -1;
		const uint8_t *data = hakios_image_file("fw/a640", a640_stock[i].name, &size, &disk);
		if (!data || size != a640_stock[i].size || (disk != 0 && disk != 1) || (i && disk != source)) {
			printf("adreno: A640 firmware %s missing, wrong size or different RAM disk (md%d, %llu bytes)\n",
			    a640_stock[i].name, disk, (unsigned long long)size);
			return false;
		}
		SHA256_CTX ctx;
		uint8_t digest[32];
		SHA256_Init(&ctx);
		SHA256_Update(&ctx, data, (size_t)size);
		SHA256_Final(digest, &ctx);
		if (memcmp(digest, a640_stock[i].sha256, sizeof(digest))) {
			printf("adreno: A640 stock SHA-256 mismatch for %s in md%d\n", a640_stock[i].name, disk);
			return false;
		}
		files[i] = (struct a640_file){ data, (size_t)size };
		source = disk;
	}
	if (!a640_sqe_version(files[A640_SQE], &sqe) || !a640_gmu_layout(files[A640_GMU], &gmu) ||
	    !a640_zap_layout(files, &load)) {
		printf("adreno: A640 SQE/GMU/ZAP stock layout rejected\n");
		return false;
	}
	printf("adreno: A640 verified stock firmware in md%d; SQE %#x GMU %#x (%u blocks) ZAP PT_LOAD %u bytes\n",
	    source, sqe, gmu.version, gmu.blocks, load);
	printf("adreno: A640 GMU payload bytes: ITCM %u I-cache %u DTCM %u D-cache %u\n",
	    gmu.bytes[0], gmu.bytes[1], gmu.bytes[2], gmu.bytes[3]);
	return true;
}

/* Linux v6.12 qcom_scm.c: convention probe (atomic), then ordinary
 * __qcom_scm_is_call_available() and qcom_scm_pas_supported(). */
static bool
adreno640_probe_pas_caps(void)
{
	static const struct { const char *name; uint32_t fn; } operations[] = {
		{ "INIT_IMAGE", SCM_PAS_INIT_IMAGE }, { "MEM_SETUP", SCM_PAS_MEM_SETUP },
		{ "AUTH_AND_RESET", SCM_PAS_AUTH_AND_RESET }, { "SHUTDOWN", SCM_PAS_SHUTDOWN },
		{ "IS_SUPPORTED", SCM_PAS_IS_SUPPORTED },
	};
	uint64_t how = SCM_SIP | SCM_64, answer = 0;
	int rc = hakios_scm_call(SCM_FAST | how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_IS_CALL_AVAILABLE, 0, 0, &answer);
	if (rc || answer != 1) {
		how = SCM_SIP;
		answer = 0;
		rc = hakios_scm_call(SCM_FAST | how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
		    SCM_SIP | SCM_IS_CALL_AVAILABLE, 0, 0, &answer);
	}
	if (rc || answer != 1) {
		printf("adreno: A640 SCM INFO unavailable: rc %d result %#llx\n", rc, (unsigned long long)answer);
		return false;
	}
	bool all_available = true;
	for (unsigned i = 0; i < sizeof(operations) / sizeof(operations[0]); i++) {
		answer = 0;
		rc = hakios_scm_call(how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
		    SCM_SIP | operations[i].fn, 0, 0, &answer);
		printf("adreno: A640 PAS availability %s: rc %d result %#llx\n",
		    operations[i].name, rc, (unsigned long long)answer);
		if (rc || !answer) {
			all_available = false;
			if (operations[i].fn == SCM_PAS_IS_SUPPORTED) {
				return false;
			}
		}
	}
	answer = 0;
	rc = hakios_scm_call(how | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, 13, 0, 0, &answer);
	printf("adreno: A640 PAS_IS_SUPPORTED(13): rc %d result %#llx (capability query only)\n",
	    rc, (unsigned long long)answer);
	return all_available && rc == 0 && answer != 0;
}
#endif
