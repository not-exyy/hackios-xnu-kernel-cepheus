#ifndef CEPHEUS_A640_TRACE_RAM_H
#define CEPHEUS_A640_TRACE_RAM_H

/* Include after the isolated EFI loader's console.c. Its clean_dcache() uses
 * DC CVAC to PoC and DSB SY. Each command runs synchronously on the boot CPU.
 * The host supplies a fresh nonzero nonce per experiment, including on read.
 * Entry 0 starts the run. Entries 1..8 certify its completed steps. */
#define TRACE_RAM_BASE       UINT64_C(0xf0000000)
#define TRACE_RAM_WINDOW     UINT64_C(0x04000000)
#define TRACE_RAM_PAGE       (TRACE_RAM_BASE + TRACE_RAM_WINDOW - 4096)
#define TRACE_RAM_STEPS      8u
#define TRACE_RAM_TAG        UINT32_C(0x31524354) /* little-endian "TCR1" */

enum trace_ram_result {
	TRACE_RAM_OK, TRACE_RAM_ABSENT, TRACE_RAM_UNAVAILABLE, TRACE_RAM_ORDER
};

struct trace_ram_record {
	uint32_t tag, checksum;
	uint64_t nonce;
	uint8_t reserved[48];
};

_Static_assert(sizeof(struct trace_ram_record) == 64, "trace record layout");
_Static_assert(sizeof(struct trace_ram_record) * (TRACE_RAM_STEPS + 1) <= 4096, "trace page");
_Static_assert(PAYLOAD_BASE == TRACE_RAM_BASE && PAYLOAD_MAX_SIZE == TRACE_RAM_WINDOW,
    "this probe is for the cepheus Mu XNUP reservation");

static volatile struct trace_ram_record *
trace_ram_open(void)
{
	static uint64_t map[8192];
	uint64_t size = sizeof(map), key, stride;
	uint32_t version;
	if (EFI_ERROR(BS->get_memory_map(&size, map, &key, &stride, &version)) ||
	    size > sizeof(map) || version != 1 || stride < sizeof(efi_memory_descriptor) ||
	    stride % sizeof(uint64_t) || size % stride) {
		return NULL;
	}
	/* Require the exact reserved descriptor seen on cepheus. No reads from
	 * either physical address until the ownership check succeeds. */
	unsigned owners = 0;
	for (uint64_t off = 0; off < size; off += stride) {
		const efi_memory_descriptor *d = (const void *)((const uint8_t *)map + off);
		if (d->pages == 0 || d->pages > (UINT64_MAX - d->phys_start) / 4096) {
			return NULL;
		}
		uint64_t end = d->phys_start + d->pages * 4096;
		if (d->phys_start >= TRACE_RAM_BASE + TRACE_RAM_WINDOW || end <= TRACE_RAM_BASE) {
			continue;
		}
		if (d->type != 0 || d->phys_start != TRACE_RAM_BASE ||
		    d->pages != TRACE_RAM_WINDOW / 4096 || ++owners != 1) {
			return NULL;
		}
	}
	if (owners != 1) {
		return NULL;
	}
	const volatile struct payload_header *ph = (const void *)(uintptr_t)TRACE_RAM_BASE;
	if (ph->magic != PAYLOAD_MAGIC || !ph->size ||
	    ph->size > TRACE_RAM_PAGE - TRACE_RAM_BASE - sizeof(*ph)) {
		return NULL;
	}
	return (volatile struct trace_ram_record *)(uintptr_t)TRACE_RAM_PAGE;
}

/* CRC-32/ISO-HDLC of (format tag LE32, nonce LE64, slot index byte). */
static uint32_t
trace_ram_checksum(uint64_t nonce, unsigned step)
{
	uint32_t crc = UINT32_MAX;
	for (unsigned i = 0; i < 13; i++) {
		uint8_t byte;
		if (i < 4) {
			byte = (uint8_t)(TRACE_RAM_TAG >> (8 * i));
		} else if (i < 12) {
			byte = (uint8_t)(nonce >> (8 * (i - 4)));
		} else {
			byte = (uint8_t)step;
		}
		crc ^= byte;
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ ((0u - (crc & 1u)) & UINT32_C(0xedb88320));
		}
	}
	return ~crc;
}

static int
trace_ram_valid(const volatile struct trace_ram_record *records, uint64_t nonce, unsigned step)
{
	return records[step].tag == TRACE_RAM_TAG && records[step].nonce == nonce &&
	    records[step].checksum == trace_ram_checksum(nonce, step);
}

static void
trace_ram_commit(volatile struct trace_ram_record *records, uint64_t nonce, unsigned step)
{
	volatile struct trace_ram_record *r = &records[step];
	uint64_t addr = (uint64_t)(uintptr_t)r;
	r->nonce = nonce;
	r->checksum = trace_ram_checksum(nonce, step);
	clean_dcache(addr, addr + 16);
	r->tag = TRACE_RAM_TAG;
	clean_dcache(addr, addr + 4);
}

static enum trace_ram_result
trace_ram_begin(uint64_t nonce)
{
	volatile struct trace_ram_record *r = nonce ? trace_ram_open() : NULL;
	if (!r) {
		return TRACE_RAM_UNAVAILABLE;
	}
	if (!trace_ram_valid(r, nonce, 0)) {
		/* Invalidate the old header before clearing its slots. Commit the new
		 * header only after all those invalidations are at PoC. */
		uint64_t addr = (uint64_t)(uintptr_t)r;
		r[0].tag = 0;
		clean_dcache(addr, addr + 4);
		for (unsigned n = 1; n <= TRACE_RAM_STEPS; n++) {
			r[n].tag = 0;
		}
		clean_dcache(addr, addr + TRACE_RAM_STEPS * sizeof(*r) + 4);
		trace_ram_commit(r, nonce, 0);
	}
	return TRACE_RAM_OK;
}

static unsigned
trace_ram_completed(const volatile struct trace_ram_record *r, uint64_t nonce)
{
	unsigned n = 0;
	while (n < TRACE_RAM_STEPS && trace_ram_valid(r, nonce, n + 1)) {
		n++;
	}
	return n;
}

static enum trace_ram_result
trace_ram_read(uint64_t nonce, unsigned *completed)
{
	if (!completed || !nonce) {
		return TRACE_RAM_UNAVAILABLE;
	}
	*completed = 0;
	const volatile struct trace_ram_record *r = trace_ram_open();
	if (!r) {
		return TRACE_RAM_UNAVAILABLE;
	}
	if (!trace_ram_valid(r, nonce, 0)) {
		return TRACE_RAM_ABSENT;
	}
	*completed = trace_ram_completed(r, nonce);
	return TRACE_RAM_OK;
}

static enum trace_ram_result
trace_ram_mark(uint64_t nonce, unsigned step)
{
	if (!step || step > TRACE_RAM_STEPS) {
		return TRACE_RAM_ORDER;
	}
	volatile struct trace_ram_record *r = nonce ? trace_ram_open() : NULL;
	if (!r) {
		return TRACE_RAM_UNAVAILABLE;
	}
	if (!trace_ram_valid(r, nonce, 0)) {
		return TRACE_RAM_ABSENT;
	}
	unsigned done = trace_ram_completed(r, nonce);
	if (step <= done) {
		return TRACE_RAM_OK;
	}
	if (step != done + 1 || r[step].tag != 0) {
		return TRACE_RAM_ORDER;
	}
	trace_ram_commit(r, nonce, step);
	return TRACE_RAM_OK;
}
#endif
