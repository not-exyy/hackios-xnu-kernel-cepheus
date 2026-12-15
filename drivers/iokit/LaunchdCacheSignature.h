/* The launchd job cache from iPhone12,1 build 24B156. The 20-byte CDHash is
 * entry 416 in the static trust cache independently retrieved from Apple's
 * restore CDN. The remaining bytes pin the complete SHA-256 CodeDirectory.
 * This policy trusts that single artifact, independently of the APFS image.
 */
#ifndef HAKIOS_LAUNCHD_CACHE_SIGNATURE_H
#define HAKIOS_LAUNCHD_CACHE_SIGNATURE_H

namespace launchd_cache {
constexpr size_t pageSize = 4096;
constexpr size_t cacheSize = 2534100;
constexpr size_t signatureSize = 20109;
constexpr size_t directoryOffset = 44;
constexpr size_t directorySize = 20017;
constexpr size_t hashesOffset = 209;
constexpr size_t digestSize = 32;
constexpr size_t cdhashSize = 20;
constexpr uint8_t trustedDirectory[digestSize] = {
	0x1a, 0x73, 0xfd, 0xd2, 0x46, 0x0d, 0x44, 0xf7, 0xd3, 0x88, 0xd5, 0x2e, 0x22, 0x9a, 0x2f, 0xd7,
	0x7a, 0x4b, 0x37, 0xbd, 0x9c, 0x09, 0x11, 0xe2, 0x5d, 0x22, 0xcd, 0x51, 0x62, 0x04, 0xcb, 0x99,
};
constexpr uint8_t trustedEnvelope[digestSize] = {
	0x4b, 0x9e, 0xc4, 0x28, 0x33, 0x82, 0x56, 0x94, 0x19, 0x22, 0x83, 0x8a, 0x9f, 0x15, 0xca, 0x07,
	0xfa, 0xe2, 0xf1, 0xee, 0xfc, 0xd1, 0x74, 0x92, 0xa5, 0x1d, 0x70, 0xbe, 0x43, 0x6e, 0xaa, 0x1a,
};
static_assert(directoryOffset + directorySize <= signatureSize, "the CodeDirectory fits in the signature");
static_assert(hashesOffset + ((cacheSize + pageSize - 1) / pageSize) * digestSize == directorySize,
    "there is one hash for every page, including the last partial page");

/* Verify the exact detached format before using any offsets. The signature is
 * ad hoc, so its authority comes from the pinned CodeDirectory, not from a CMS.
 */
template <typename Reader, typename SHA256>
bool verify(const uint8_t *signature, size_t signatureLength, size_t cacheLength, uint8_t *page,
    Reader readPage, SHA256 hash)
{
	uint8_t digest[digestSize];

	if (signatureLength != signatureSize || cacheLength != cacheSize) {
		return false;
	}
	hash(signature, signatureLength, digest);
	if (memcmp(digest, trustedEnvelope, sizeof(digest)) != 0) {
		return false;
	}
	const uint8_t *directory = signature + directoryOffset;
	hash(directory, directorySize, digest);
	if (memcmp(digest, trustedDirectory, sizeof(digest)) != 0) {
		return false;
	}
	const uint8_t *expected = directory + hashesOffset;
	for (size_t at = 0; at < cacheLength; at += pageSize, expected += digestSize) {
		size_t length = cacheLength - at < pageSize ? cacheLength - at : pageSize;
		if (!readPage(at, page, length)) {
			return false;
		}
		hash(page, length, digest);
		if (memcmp(digest, expected, sizeof(digest)) != 0) {
			return false;
		}
	}
	return true;
}
}

#endif
