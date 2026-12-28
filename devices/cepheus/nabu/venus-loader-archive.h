/*
 * OpenDuet, Mi 9 archive profile only. The builder binds this image to one
 * pair of backed-up var_store headers and both copies of the installed GPT.
 * Whole-unit EFI handles always reject writes. Only the matching partition
 * may issue a single var_store transaction to the selected, older slot.
 */
#define VA_BLOCK    4096ULL
#define VA_DARWIN   CEPHEUS_DARWIN_FIRST
#define VA_END      CEPHEUS_DARWIN_LAST
#define VA_LAST     CEPHEUS_DISK_LAST
#define VA_SLOT_LEN 524288ULL
#define VA_FIRST    (2097152ULL + VA_SLOT * VA_SLOT_LEN)
#define VA_LIMIT    (VA_FIRST + VA_SLOT_LEN)
_Static_assert(VA_SLOT == 0 || VA_SLOT == 1, "wrong var_store slot");
_Static_assert(VA_LIMIT <= 3145728ULL && VA_DARWIN + VA_LIMIT <= VA_END, "bad archive bounds");

static struct ufs_part *va_part;
static enum { VA_LOCKED, VA_EMPTY_HEADER, VA_PAYLOAD } va_state;

/* Last check at the SCSI command boundary. This loader has one command in
 * flight. Only the exact write armed by va_write can reach the controller. */
static uint64_t va_armed_lba, va_armed_bytes;
static int va_dirty;

static int va_command(uint8_t lun, const uint8_t *cdb, unsigned len, int dir, void *data, uint32_t bytes)
{
	static const uint8_t sync[10] = {0x35};
	if (!cdb || len != 10) return 0;
	if (dir == UFS_IN && (cdb[0] == 0x25 || cdb[0] == 0x28)) return 1;
	if (lun || duet_config.flags != DUET_CEPHEUS_GPU || !va_part) return 0;
	if (dir == UFS_NONE)
		return va_dirty && !bytes && !data && bytes_same(sync, cdb, 10);
	if (dir != UFS_OUT || cdb[0] != 0x2a || cdb[1] != 8 || cdb[6] || cdb[9] ||
	    !data || !bytes || bytes > UFS_BOUNCE || bytes != va_armed_bytes || va_dirty) return 0;
	uint64_t lba = be32(cdb + 2), count = ((uint32_t)cdb[7] << 8) | cdb[8];
	return lba == va_armed_lba && bytes == count * VA_BLOCK && lba >= VA_DARWIN + VA_FIRST &&
	    lba < VA_DARWIN + VA_LIMIT && count <= VA_DARWIN + VA_LIMIT - lba;
}

/* VA_AFTER_IO */
static int va_identity(struct ufs_part *part)
{
	return duet_config.flags == DUET_CEPHEUS_GPU && ufs_hc == 0x01d84000 &&
	    part->unit == &ufs_units[0] && part->unit->lun == 0 &&
	    part->unit->media.last_block == VA_LAST && part->unit->media.block_size == VA_BLOCK &&
	    part->unit->media.read_only && !part->unit->media.logical &&
	    part->start == VA_DARWIN && part->media.last_block == VA_END - VA_DARWIN &&
	    part->media.block_size == VA_BLOCK && part->media.logical &&
	    bytes_same(part->info + 16, va_gpt[1] + 31 * 128, 128);
}

/* Check again immediately before the first write. The bounce buffer here
 * is private to OpenDuet. Its upper half lies below 4 GiB and is aligned. */
static int va_matches(struct ufs_part *part)
{
	static const uint64_t blocks[] = {1, 2, VA_LAST, VA_END + 1,
	    VA_DARWIN + 2097152, VA_DARWIN + 2097152 + VA_SLOT_LEN};
	uint8_t *scratch = ufs_bounce + UFS_BOUNCE / 2;
	if (!va_identity(part)) return 0;
	for (unsigned i = 0; i < 6; i++) {
		const uint8_t *expected = i < 4 ? va_gpt[i] : va_heads[i - 4];
		if (ufs_read_blocks(&part->unit->bio, part->unit->media.media_id, blocks[i],
		    VA_BLOCK, scratch) != EFI_SUCCESS || !bytes_same(scratch, expected, VA_BLOCK)) return 0;
	}
	return 1;
}

static void va_prepare(void)
{
	for (unsigned i = 0; i < ufs_part_count; i++) {
		struct ufs_part *part = &ufs_parts[i];
		if (!va_identity(part)) continue;
		if (va_part || !va_matches(part)) return;
		va_part = part;
	}
	if (va_part) {
		va_part->media.read_only = 0;
		va_state = VA_EMPTY_HEADER;
		say("  var_store: backup matched, inactive slot", VA_SLOT);
	}
}

static int va_zero(const uint8_t *p, unsigned n)
{
	for (unsigned i = 0; i < n; i++) if (p[i]) return 0;
	return 1;
}

static int va_commit(const uint8_t *p)
{
	uint8_t header[56];
	memcpy(header, p, sizeof(header));
	memset(header + 52, 0, 4);
	return bytes_same(p, "RDWVAR\0", 8) && le32(p + 8) == 1 && le32(p + 12) == VA_SLOT &&
	    le64(p + 16) == VA_NEXT && le64(p + 24) && le64(p + 24) <= (VA_SLOT_LEN - 1) * VA_BLOCK &&
	    le64(p + 32) && crc32_of(header, sizeof(header)) == le32(p + 52) &&
	    va_zero(p + 56, VA_BLOCK - 56);
}

static efi_status va_write(struct ufs_part *part, uint64_t lba, uint64_t size, void *buffer)
{
	if (va_dirty || !va_part || part != va_part || va_state == VA_LOCKED || !va_identity(part) ||
	    part->media.read_only || !buffer || !size || size > UFS_BOUNCE || size % VA_BLOCK ||
	    lba < VA_FIRST || lba >= VA_LIMIT || size / VA_BLOCK > VA_LIMIT - lba)
		return EFI_WRITE_PROTECTED;
	int commit = 0;
	if (va_state == VA_EMPTY_HEADER) {
		if (lba != VA_FIRST || size != VA_BLOCK || !va_zero(buffer, VA_BLOCK) || !va_matches(part))
			return EFI_WRITE_PROTECTED;
	} else if (lba == VA_FIRST) {
		if (size != VA_BLOCK || !va_commit(buffer)) return EFI_WRITE_PROTECTED;
		commit = 1;
	}
	/* No retry after an I/O failure, and no second save in the same boot. */
	va_state = VA_LOCKED;
	va_armed_lba = VA_DARWIN + lba;
	va_armed_bytes = size;
	efi_status st = ufs_io(&part->unit->bio, part->unit->media.media_id,
	    VA_DARWIN + lba, size, buffer, 1);
	va_armed_bytes = 0;
	va_dirty = st == EFI_SUCCESS;
	if (va_dirty && !commit) va_state = VA_PAYLOAD;
	return st;
}
