/* Part of the loader (included by loader.c, not compiled alone): read-only GPT snapshot.
 * XGPT0001: 4096-byte descriptor, primary header (4096), primary table (span),
 * backup header (4096), backup table (span). No partition payload is read.
 */
static uint8_t gpt_snapshot_data[2 * 1024 * 1024] __attribute__((aligned(4096)));
static uint64_t gpt_snapshot_size;
static efi_block_io *gpt_snapshot_bio;

static int
gpt_header_ok(uint8_t *p, uint64_t at, uint64_t last)
{
	uint32_t size = *(uint32_t *)(p + 12), saved = *(uint32_t *)(p + 16);
	if (memcmp(p, "EFI PART", 8) || size < 92 || size > 512 ||
	    *(uint64_t *)(p + 24) != at || *(uint64_t *)(p + 32) != (at == 1 ? last : 1)) {
		return 0;
	}
	*(uint32_t *)(p + 16) = 0;
	uint32_t actual = block_gpt_crc32(p, size);
	*(uint32_t *)(p + 16) = saved;
	return saved == actual;
}

static const char *
gpt_snapshot(uint64_t wanted)
{
	static const efi_guid guid = EFI_BLOCK_IO_GUID;
	efi_handle *handles;
	uint64_t count, unit = 0;
	efi_block_io *bio = NULL;

	gpt_snapshot_size = 0;
	gpt_snapshot_bio = NULL;
	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &guid, NULL, &count, &handles))) {
		return "no raw Block I/O";
	}
	for (uint64_t i = 0; i < count; i++) {
		efi_block_io *candidate;
		if (EFI_ERROR(BS->handle_protocol(handles[i], &guid, (void **)&candidate)) || candidate->media->logical) {
			continue;
		}
		if (unit++ == wanted) { bio = candidate; break; }
	}
	BS->free_pool(handles);
	if (bio == NULL) { return "no such raw unit"; }
	uint64_t bs = bio->media->block_size, last = bio->media->last_block;
	if (bs < 512 || bs > 4096 || (bs & (bs - 1)) || last < 3 || bio->media->io_align > 4096 ||
	    (bio->media->io_align && (bio->media->io_align & (bio->media->io_align - 1)))) {
		return "unsupported block geometry";
	}
	memset(gpt_snapshot_data, 0, sizeof(gpt_snapshot_data));
	uint8_t *primary = gpt_snapshot_data + 4096;
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, 1, bs, primary)) || !gpt_header_ok(primary, 1, last)) {
		return "invalid primary GPT header (nothing written)";
	}
	uint64_t entries = *(uint32_t *)(primary + 80), width = *(uint32_t *)(primary + 84);
	if (!entries || entries > 4096 || width < 128 || width > 4096 || width % 8) { return "invalid GPT entry geometry"; }
	uint64_t bytes = entries * width, io = (bytes + bs - 1) & ~(bs - 1), span = (io + 4095) & ~4095ULL;
	if (span > (sizeof(gpt_snapshot_data) - 3 * 4096) / 2) { return "GPT tables too large"; }
	uint8_t *pt = primary + 4096, *backup = pt + span, *bt = backup + 4096;
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, last, bs, backup)) || !gpt_header_ok(backup, last, last)) {
		return "invalid backup GPT header (nothing written)";
	}
	if (*(uint32_t *)(backup + 80) != entries || *(uint32_t *)(backup + 84) != width ||
	    memcmp(primary + 40, backup + 40, 32)) { return "GPT header copies disagree"; }
	uint64_t plba = *(uint64_t *)(primary + 72), blba = *(uint64_t *)(backup + 72), blocks = io / bs;
	uint64_t first_usable = *(uint64_t *)(primary + 40), last_usable = *(uint64_t *)(primary + 48);
	if (plba < 2 || blba < 2 || plba >= last || blba >= last || blocks > last - plba || blocks > last - blba) {
		return "GPT table outside device";
	}
	if (first_usable > last_usable || last_usable >= last || plba + blocks > first_usable || blba <= last_usable) {
		return "GPT table overlaps usable partition space";
	}
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, plba, io, pt)) ||
	    EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, blba, io, bt)) ||
	    block_gpt_crc32(pt, bytes) != *(uint32_t *)(primary + 88) ||
	    block_gpt_crc32(bt, bytes) != *(uint32_t *)(backup + 88) || memcmp(pt, bt, bytes)) {
		return "GPT table CRC or copies disagree";
	}
	memcpy(gpt_snapshot_data, "XGPT0001", 8);
	*(uint32_t *)(gpt_snapshot_data + 8) = (uint32_t)wanted;
	*(uint32_t *)(gpt_snapshot_data + 12) = (uint32_t)bs;
	*(uint64_t *)(gpt_snapshot_data + 16) = last;
	*(uint32_t *)(gpt_snapshot_data + 24) = (uint32_t)bytes;
	*(uint32_t *)(gpt_snapshot_data + 28) = (uint32_t)span;
	gpt_snapshot_size = 3 * 4096 + 2 * span;
	gpt_snapshot_bio = bio;
	return NULL;
}

/* Only the named port partition, through a freshly checked pair of GPTs. */
static const char *
gpt_darwin_read(uint64_t unit, uint64_t offset, uint64_t length)
{
	const char *problem = gpt_snapshot(unit);
	if (problem != NULL) { return problem; }
	uint8_t *header = gpt_snapshot_data + 4096, *table = header + 4096;
	uint64_t count = *(uint32_t *)(header + 80), width = *(uint32_t *)(header + 84);
	uint64_t first = 0, last = 0, found = 0, own_index = 0, bs = gpt_snapshot_bio->media->block_size;
	uint64_t low = *(uint64_t *)(header + 40), high = *(uint64_t *)(header + 48);
	for (uint64_t i = 0; i < count; i++) {
		const uint8_t *e = table + i * width;
		uint8_t used = 0;
		for (unsigned j = 0; j < 16; j++) { used |= e[j]; }
		if (!used) { continue; }
		uint64_t begin = *(const uint64_t *)(e + 32), end = *(const uint64_t *)(e + 40);
		if (begin < low || begin > end || end > high) { return "partition outside usable GPT space"; }
		int matches = 1;
		for (unsigned j = 0; j <= 6; j++) {
			if (e[56 + 2*j] != (uint8_t)"darwin"[j] || e[57 + 2*j] != 0) { matches = 0; }
		}
		if (matches) { first = begin; last = end; own_index = i; found++; }
	}
	if (found != 1) { return "darwin is missing or ambiguous"; }
	for (uint64_t i = 0; i < count; i++) {
		const uint8_t *e = table + i * width;
		uint8_t used = 0;
		for (unsigned j = 0; j < 16; j++) { used |= e[j]; }
		if (!used) { continue; }
		uint64_t begin = *(const uint64_t *)(e + 32), end = *(const uint64_t *)(e + 40);
		if (i != own_index && begin <= last && end >= first) { return "partition overlaps darwin"; }
	}
	uint64_t blocks = last - first + 1;
	if (blocks > UINT64_MAX / bs || length == 0 || length > 2 * 1024 * 1024 || length > sizeof(block_buffer) ||
	    offset % bs || length % bs || offset > blocks * bs || length > blocks * bs - offset) {
		return "read outside darwin or unaligned";
	}
	if (EFI_ERROR(gpt_snapshot_bio->read_blocks(gpt_snapshot_bio, gpt_snapshot_bio->media->media_id,
	    first + offset / bs, length, block_buffer))) { return "darwin read failed"; }
	return NULL;
}
