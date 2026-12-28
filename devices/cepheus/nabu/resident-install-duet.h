/* This RAM profile has one permitted transaction. Only the exact 4 KiB
 * header and the body compiled into the manifest can reach LUN 0.
 * Whole devices remain read-only, including the parent of darwin. */
#define VA_DARWIN CEPHEUS_DARWIN_FIRST
#define VA_END    CEPHEUS_DARWIN_LAST
#define VA_LAST   CEPHEUS_DISK_LAST
#define VA_LIMIT  (RI_FIRST + RI_BYTES / RI_BLOCK)
_Static_assert(RI_FIRST == 2042368 && RI_BLOCK == 4096 && RI_CHUNK == 2097152, "wrong window");
_Static_assert(RI_BYTES % RI_BLOCK == 0 && RI_BYTES > RI_BLOCK && VA_LIMIT <= 2075136 &&
               VA_LIMIT < 2091520 && VA_DARWIN + VA_LIMIT < VA_END, "bad package length");
_Static_assert(RI_CHUNK <= UFS_BOUNCE / 2 && RI_COUNT == 1 + (RI_BYTES - RI_BLOCK + RI_CHUNK - 1) / RI_CHUNK,
               "bad piece count");
_Static_assert(sizeof(ri_hashes) == RI_COUNT * 32, "wrong digest count");

static struct ufs_part *va_part;
static enum { VA_LOCKED, VA_READY } va_state;
static unsigned va_index;
static uint64_t va_armed_lba, va_armed_bytes;
static int va_dirty;

static int va_command(uint8_t lun, const uint8_t *cdb, unsigned len, int dir, void *data, uint32_t bytes)
{
	static const uint8_t sync[10] = {0x35};
	if (!cdb || len != 10) return 0;
	if (dir == UFS_IN && (cdb[0] == 0x25 || cdb[0] == 0x28)) return 1;
	if (lun || duet_config.flags != DUET_CEPHEUS_GPU || !va_part || va_state != VA_LOCKED) return 0;
	if (dir == UFS_NONE)
		return va_dirty && !bytes && !data && bytes_same(sync, cdb, 10);
	if (dir != UFS_OUT || cdb[0] != 0x2a || cdb[1] != 8 || cdb[6] || cdb[9] ||
	    !data || data != ufs_bounce || !bytes || bytes > RI_CHUNK || bytes != va_armed_bytes || va_dirty) return 0;
	uint64_t lba = be32(cdb + 2), count = ((uint32_t)cdb[7] << 8) | cdb[8];
	return lba == va_armed_lba && bytes == count * RI_BLOCK && lba >= VA_DARWIN + RI_FIRST &&
	    lba < VA_DARWIN + VA_LIMIT && count <= VA_DARWIN + VA_LIMIT - lba;
}

/* VA_AFTER_IO */
static int va_identity(struct ufs_part *part)
{
	return duet_config.flags == DUET_CEPHEUS_GPU && ufs_hc == 0x01d84000 &&
	    part->unit == &ufs_units[0] && part->unit->lun == 0 &&
	    part->unit->media.last_block == VA_LAST && part->unit->media.block_size == RI_BLOCK &&
	    part->unit->media.read_only && !part->unit->media.logical &&
	    part->start == VA_DARWIN && part->media.last_block == VA_END - VA_DARWIN &&
	    part->media.block_size == RI_BLOCK && part->media.logical &&
	    bytes_same(part->info + 16, va_gpt[1] + 31 * 128, 128);
}

static int va_matches(struct ufs_part *part)
{
	static const uint64_t blocks[] = {1, 2, VA_LAST, VA_END + 1};
	uint8_t *scratch = ufs_bounce + UFS_BOUNCE / 2;
	if (!va_identity(part)) return 0;
	for (unsigned i = 0; i < 4; i++) {
		memset(scratch, 0xff, RI_BLOCK);
		if (ufs_read_blocks(&part->unit->bio, part->unit->media.media_id, blocks[i],
		    RI_BLOCK, scratch) != EFI_SUCCESS || !bytes_same(scratch, va_gpt[i], RI_BLOCK)) return 0;
	}
	return 1;
}

static void va_prepare(void)
{
	struct ufs_part *found = NULL;
	for (unsigned i = 0; i < ufs_part_count; i++) {
		struct ufs_part *part = &ufs_parts[i];
		if (!va_identity(part)) continue;
		if (found || !va_matches(part)) return;
		found = part;
	}
	if (found) {
		va_part = found;
		va_part->media.read_only = 0;
		va_state = VA_READY;
		say("  resident package, expected pieces", RI_COUNT);
	}
}

/* SHA-256 for whole 4 KiB sectors only. The final padding block contains
 * no data and the bit length always fits into its last four bytes. */
static uint32_t ri_rotr(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32 - n));
}

static int ri_matches(const uint8_t *data, unsigned i)
{
	static const uint32_t k[64] = {
		0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
		0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
		0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
		0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
		0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
		0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
		0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
		0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
	};
	uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
	unsigned n = ri_size(i);
	for (unsigned pos = 0; pos <= n; pos += 64) {
		uint32_t w[64];
		for (unsigned j = 0; j < 16; j++)
			w[j] = pos < n ? be32(data + pos + 4*j) : j == 0 ? 0x80000000u : j == 15 ? n * 8 : 0;
		for (unsigned j = 16; j < 64; j++) {
			uint32_t x = w[j-15], y = w[j-2];
			w[j] = w[j-16] + (ri_rotr(x,7) ^ ri_rotr(x,18) ^ (x>>3)) +
			       w[j-7] + (ri_rotr(y,17) ^ ri_rotr(y,19) ^ (y>>10));
		}
		uint32_t a=h[0], b=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], z=h[7];
		for (unsigned j = 0; j < 64; j++) {
			uint32_t t = z + (ri_rotr(e,6) ^ ri_rotr(e,11) ^ ri_rotr(e,25)) +
			             ((e & f) ^ (~e & g)) + k[j] + w[j];
			uint32_t u = (ri_rotr(a,2) ^ ri_rotr(a,13) ^ ri_rotr(a,22)) +
			             ((a & b) ^ (a & c) ^ (b & c));
			z=g; g=f; f=e; e=d+t; d=c; c=b; b=a; a=t+u;
		}
		h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=z;
	}
	for (unsigned j = 0; j < 8; j++) if (h[j] != ri_hashes[i][j]) return 0;
	return 1;
}

static int ri_read_piece(unsigned i, int blank)
{
	uint8_t *scratch = ufs_bounce + UFS_BOUNCE / 2;
	unsigned n = ri_size(i);
	struct ufs_unit *unit = va_part->unit;
	memset(scratch, 0xff, n);
	if (ufs_read_blocks(&unit->bio, unit->media.media_id, VA_DARWIN + ri_lba(i), n, scratch) != EFI_SUCCESS)
		return 0;
	if (!blank) return ri_matches(scratch, i);
	for (unsigned j = 0; j < n; j++) if (scratch[j]) return 0;
	return 1;
}

static efi_status va_write(struct ufs_part *part, uint64_t lba, uint64_t size, void *buffer)
{
	unsigned i = va_index;
	if (va_dirty || !va_part || part != va_part || va_state != VA_READY || i >= RI_COUNT ||
	    part->media.read_only || !buffer || size != ri_size(i) || lba != ri_lba(i) ||
	    lba < RI_FIRST || lba >= VA_LIMIT || size / RI_BLOCK > VA_LIMIT - lba)
		return EFI_WRITE_PROTECTED;

	/* Fail closed on any mismatch or I/O error. Never retry a write. */
	va_state = VA_LOCKED;
	part->media.read_only = 1;
	if (!va_matches(part)) return RI_GPT;
	if (!i) {
		/* Even a nonzero byte in the last piece prevents the first write. */
		for (unsigned j = 0; j < RI_COUNT; j++)
			if (!ri_read_piece(j, 1)) return RI_NOT_EMPTY;
	}
	if (i == RI_COUNT - 1) {
		/* Commit only after verifying the entire body from persistent storage. */
		for (unsigned j = 0; j < i; j++)
			if (!ri_read_piece(j, 0)) return RI_BODY;
	}
	if (!ri_read_piece(i, 1)) return RI_NOT_EMPTY;
	/* Freeze the incoming data in private, aligned DMA memory before hashing.
	 * Issue exactly one WRITE(10) from these same bytes, then flush and re-read. */
	memcpy(ufs_bounce, buffer, size);
	if (!ri_matches(ufs_bounce, i)) return RI_DIGEST;
	va_armed_lba = VA_DARWIN + lba;
	va_armed_bytes = size;
	efi_status st = ufs_io(&part->unit->bio, part->unit->media.media_id,
	    va_armed_lba, size, ufs_bounce, 1);
	va_armed_bytes = 0;
	if (st != EFI_SUCCESS) return RI_WRITE;
	va_dirty = 1;
	if (ufs_flush_blocks(&part->unit->bio) != EFI_SUCCESS) return RI_FLUSH;
	if (!ri_read_piece(i, 0)) return RI_READBACK;
	if (++va_index < RI_COUNT) {
		part->media.read_only = 0;
		va_state = VA_READY;
	}
	return EFI_SUCCESS;
}
