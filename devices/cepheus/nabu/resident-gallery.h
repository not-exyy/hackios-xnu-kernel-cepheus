/* Compiled independently into the Mi 9 OpenDuet and RX2 images. The only
 * empty slot is a whole zero block, as left by a torn transaction. A bad
 * nonzero header, an ambiguous pair or an exhausted counter denies writing. */
#ifndef RESIDENT_GALLERY_FORMAT
#define RESIDENT_GALLERY_FORMAT
#define RG_FIRST 2097152ULL
#define RG_BLOCKS 524288ULL
#define RG_BYTES 4096ULL

static uint32_t rg_u32(const uint8_t *p)
{
	uint32_t n;
	__builtin_memcpy(&n, p, sizeof(n));
	return n;
}

static uint64_t rg_u64(const uint8_t *p)
{
	uint64_t n;
	__builtin_memcpy(&n, p, sizeof(n));
	return n;
}

static int rg_header(const uint8_t *p, unsigned index)
{
	for (unsigned j = 56; j < RG_BYTES; j++) if (p[j]) return 0;
	uint64_t size = rg_u64(p + 24), entries = rg_u64(p + 32);
	if (!rg_u64(p)) {
		for (unsigned j = 8; j < 56; j++) if (p[j]) return 0;
		return 1;
	}
	if (rg_u64(p) != 0x524156574452ULL /* RDWVAR\0\0 */ || rg_u32(p + 8) != 1 ||
	    rg_u32(p + 12) != index || !rg_u64(p + 16) || (size & 7) ||
	    size > (RG_BLOCKS - 1) * RG_BYTES || !entries || entries > size / 56) return 0;
	uint8_t header[56] = {0};
	__builtin_memcpy(header, p, 52);
#ifdef RG_OPENDUET
	return crc32_of(header, 56) == rg_u32(p + 52);
#else
	return ufs_crc32(header, 56) == rg_u32(p + 52);
#endif
}

/* Return the older slot plus one, or zero to keep both read-only. */
static unsigned rg_choose(const uint8_t *a, const uint8_t *b)
{
	if (!rg_header(a, 0) || !rg_header(b, 1)) return 0;
	uint64_t x = rg_u64(a + 16), y = rg_u64(b + 16);
	if (x == y || x == ~0ULL || y == ~0ULL) return 0;
	return x < y ? 1 : 2;
}
#endif

#ifdef RG_OPENDUET
_Static_assert(VA_SLOT_LEN == RG_BLOCKS && VA_BLOCK == RG_BYTES &&
    RG_FIRST + 2 * RG_BLOCKS == 3145728ULL && VA_DARWIN + 3145728ULL <= VA_END,
    "resident archive bounds");

/* Mi 9 (Kryo 485) has ARMv8 CRC32. Keep the IEEE polynomial, not CRC32C.
 * The check runs before booting RX2, never inside a timed XNU block request. */
#ifdef __aarch64__
__attribute__((target("crc")))
#endif
static uint32_t rg_update(uint32_t c, const uint8_t *p, uint32_t n)
{
#ifdef __aarch64__
	while (n >= 8) {
		c = __builtin_arm_crc32d(c, rg_u64(p));
		p += 8;
		n -= 8;
	}
#endif
	while (n--) {
		c ^= *p++;
		for (unsigned i = 0; i < 8; i++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
	}
	return c;
}

static int rg_archive(struct ufs_part *part, unsigned i)
{
	uint64_t left = rg_u64(va_heads[i] + 24), lba = part->start + RG_FIRST + i * RG_BLOCKS + 1;
	uint32_t crc = ~0u;
	while (left) {
		uint32_t n = left < UFS_BOUNCE ? (uint32_t)left : UFS_BOUNCE;
		uint32_t size = (n + 4095u) & ~4095u;
		if (ufs_read_blocks(&part->unit->bio, part->unit->media.media_id, lba, size, ufs_bounce)
		    != EFI_SUCCESS) return 0;
		crc = rg_update(crc, ufs_bounce, n);
		lba += size / RG_BYTES;
		left -= n;
	}
	return ~crc == rg_u32(va_heads[i] + 48);
}

static void va_prepare(void)
{
	static int attempted;
	if (attempted) return;
	attempted = 1;
	struct ufs_part *part = NULL;
	for (unsigned i = 0; i < ufs_part_count; i++) {
		if (!va_identity(&ufs_parts[i])) continue;
		if (part) return;
		part = &ufs_parts[i];
	}
	if (!part) return;
	for (unsigned i = 0; i < 2; i++) {
		if (ufs_read_blocks(&part->unit->bio, part->unit->media.media_id,
		    part->start + RG_FIRST + i * RG_BLOCKS, RG_BYTES, ufs_bounce) != EFI_SUCCESS) return;
		__builtin_memcpy(va_heads[i], ufs_bounce, RG_BYTES);
	}
	unsigned selected = rg_choose(va_heads[0], va_heads[1]);
	/* Both copies of the pinned GPT and both observed headers are checked
	 * before and after the long read and again before invalidating a slot. */
	if (!selected || !va_matches(part) || !rg_archive(part, 0) || !rg_archive(part, 1) ||
	    !va_matches(part)) return;
	va_slot = selected - 1;
	va_next = rg_u64(va_heads[1 - va_slot] + 16) + 1;
	va_part = part;
	va_part->media.read_only = 0;
	va_state = VA_EMPTY_HEADER;
	say("  var_store: verified archive pair, inactive slot", va_slot);
}
#else
/* OpenDuet only exposes a writable partition after both payload CRCs pass.
 * RX2 independently checks the on-device headers and keeps its selection in
 * private loader memory, never trusting a field writable by the kernel. */
static unsigned rg_selected;

static unsigned rg_pick(efi_block_io *bio)
{
	if (!bio || !bio->media || !bio->media->logical || bio->media->read_only ||
	    bio->media->block_size != RG_BYTES || bio->media->last_block != CEPHEUS_DARWIN_BLOCKS - 1 ||
	    BLOCK_WRITE_FIRST != RG_FIRST || BLOCK_WRITE_END != RG_FIRST + 2 * RG_BLOCKS) return 0;
	for (unsigned i = 0; i < 2; i++) {
		if (bio->read_blocks(bio, bio->media->media_id, RG_FIRST + i * RG_BLOCKS,
		    RG_BYTES, block_buffer + i * RG_BYTES) != 0) return 0;
	}
	return rg_choose(block_buffer, block_buffer + RG_BYTES);
}

static int rg_permits(uint64_t lba, uint64_t count)
{
	if (rg_selected != 1 && rg_selected != 2) return 0;
	uint64_t start = RG_FIRST + (rg_selected - 1) * RG_BLOCKS;
	return count && lba >= start && lba < start + RG_BLOCKS && count <= start + RG_BLOCKS - lba;
}

/* Only change the one-digit placeholder in the RAM copy. The signed or
 * hashed payload itself stays byte-identical across successive boots. */
static int rg_bind(char *line, unsigned length)
{
	if (!block_write_requested) return 1;
	if (block_write_part < 0 || !block_enabled || (rg_selected != 1 && rg_selected != 2)) return 0;
	char *digit = NULL;
	for (unsigned i = 0; i + 8 <= length; i++) {
		if ((i && line[i - 1] != ' ') || memcmp(line + i, "gallery=", 8)) continue;
		if (digit || i + 8 == length || (line[i + 8] != '1' && line[i + 8] != '2') ||
		    (i + 9 < length && line[i + 9] != ' ')) return 0;
		digit = line + i + 8;
	}
	if (!digit) return 0;
	*digit = (char)('0' + rg_selected);
	return 1;
}
#endif
