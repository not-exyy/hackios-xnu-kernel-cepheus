/* Detached Stage-1 table and fixed Venus video pool for cepheus. Include
 * after venus-session.h and venus-uc.h. Serialize on the session owner.
 *
 * The caller supplies distinct private wired XNU allocations. The physical
 * resolver must accept only owned RAM and return zero on failure. Keep the
 * pages and the resolver stable until release. flush(start, end) cleans and
 * invalidates to PoC, with a completion barrier, as darwin_cache_flush does.
 * No live page-table update, TLBI, PAS, UC cache operations or MMIO here.
 * Building a replacement root never authorizes switching an active bank.
 * When cp_persist is set, the owner supplies a separate CP_NON_PIXEL
 * mapping disjoint from all these allocations. Its RAM never enters this
 * pool, including during preparation, cache maintenance and release.
 */
#ifndef CEPHEUS_VENUS_POOL_H
#define CEPHEUS_VENUS_POOL_H
#ifndef CEPHEUS_VENUS_SESSION_H
#include "venus-session.h"
#endif
#ifndef CEPHEUS_VENUS_UC_H
#include "venus-uc.h"
#endif
#include <stdbool.h>
#include <stddef.h>

#define VENUS_POOL_MAX_BYTES (32u * 1024u * 1024u)
#define VENUS_POOL_TABLE_BYTES (20u * 4096u)
#define VENUS_POOL_FIRST (VENUS_IOVA_FIRST + VENUS_HFI_SHARED_BYTES)
#define VENUS_POOL_END (VENUS_POOL_FIRST + VENUS_POOL_MAX_BYTES)

enum {
	VP_PAGE = 4096, VP_HOST = 16384, VP_LEAVES = 18,
	VP_UC_FRAME = VENUS_POOL_TABLE_BYTES / VP_HOST,
	VP_RAM_FRAME = VP_UC_FRAME + VENUS_HFI_SHARED_BYTES / VP_HOST,
	VP_FRAMES = VP_RAM_FRAME + VENUS_POOL_MAX_BYTES / VP_HOST
};
_Static_assert(VENUS_IOVA_FIRST == 0x25800000 && VENUS_POOL_END == 0x27b00000 &&
    VENUS_POOL_END <= VENUS_IOVA_END && !(VENUS_IOVA_FIRST & 0x1fffff) &&
    VENUS_POOL_TABLE_BYTES == (2 + VP_LEAVES) * VP_PAGE, "Review cepheus L1/L2/L3 layout");

typedef void (*venus_pool_flush)(uintptr_t start, uintptr_t end);

struct venus_pool_slot {
	uint32_t offset, iova, bytes; /* UINT32_MAX offset denotes external CP storage. */
};

/* Zero-initialize once in private, wired storage outside the kernel stack.
 * The object is bound to its address and must not be copied. */
struct venus_pool {
	const struct venus_pool *self;
	struct venus_session *session;
	uint64_t *table;
	uint8_t *ram;
	venus_uc_phys resolve;
	venus_pool_flush flush;
	uint32_t bytes, count, used;
	bool bound;
	struct venus_pool_slot slot[VENUS_SESSION_SLOTS];
	uint32_t frame[VP_FRAMES]; /* 16 KiB physical frame numbers */
	struct venus_session staged;
};
_Static_assert(sizeof(struct venus_pool) <= VP_HOST && sizeof(struct venus_session) <= VP_HOST,
    "Control objects span at most two XNU pages each");

static inline uint64_t
venus_pool_pa(const struct venus_pool *p, unsigned first, unsigned offset)
{
	return (uint64_t)p->frame[first + offset / VP_HOST] * VP_HOST + offset % VP_HOST;
}

/* Validate all four IOMMU granules per XNU page, including unused tail RAM.
 * On the first pass do not touch the workspace, which could alias UC in a
 * bad allocation. Reject overlap with pages containing driver/session state. */
static bool
venus_pool_frames(struct venus_pool *p, struct venus_session *s, uint64_t *table,
    uint8_t *ram, uint32_t bytes, venus_uc_phys resolve, bool record)
{
	if (!s || !bytes || bytes > VENUS_POOL_MAX_BYTES || bytes % VP_HOST || !resolve)
		return false;
	uintptr_t base[] = {(uintptr_t)table, (uintptr_t)s->hfi.base, (uintptr_t)ram,
	    (uintptr_t)p, (uintptr_t)s};
	size_t len[] = {VENUS_POOL_TABLE_BYTES, VENUS_HFI_SHARED_BYTES, bytes, sizeof(*p), sizeof(*s)};
	for (unsigned i = 0; i < 5; i++) {
		if (!base[i] || base[i] > UINTPTR_MAX - len[i] || (i < 3 && base[i] % VP_HOST)) return false;
		for (unsigned j = 0; j < i; j++)
			if (base[i] < base[j] + len[j] && base[j] < base[i] + len[i]) return false;
	}
	uintptr_t ctrl_va[4];
	uint32_t ctrl_pa[4];
	unsigned controls = 0;
	for (unsigned i = 3; i < 5; i++) {
		uintptr_t first = base[i] & ~(uintptr_t)(VP_HOST - 1);
		uintptr_t last = (base[i] + len[i] - 1) & ~(uintptr_t)(VP_HOST - 1);
		for (uintptr_t va = first;; va += VP_HOST) {
			uint64_t pa = resolve(va);
			if (!venus_uc_pa_valid(pa) || pa % VP_HOST) return false;
			for (unsigned j = 0; j < controls; j++)
				if (ctrl_va[j] != va && ctrl_pa[j] == pa / VP_HOST) return false;
			ctrl_va[controls] = va;
			ctrl_pa[controls++] = (uint32_t)(pa / VP_HOST);
			if (va == last) break;
		}
	}
	/* Stable resolver. Preflight all ranges before the first scratch write.
	 * At most 2245 physical frames, bounded pairwise uniqueness check. */
	for (unsigned pass = 0; pass <= (unsigned)record; pass++) {
		unsigned n = 0;
		for (unsigned i = 0; i < 3; i++) {
			for (size_t off = 0; off < len[i]; off += VP_HOST, n++) {
				uintptr_t va = base[i] + off;
				uint64_t pa = resolve(va);
				if (!venus_uc_pa_valid(pa) || pa % VP_HOST) return false;
				for (unsigned k = VP_PAGE; k < VP_HOST; k += VP_PAGE)
					if (resolve(va+k) != pa+k) return false;
				uint32_t frame = (uint32_t)(pa / VP_HOST);
				for (unsigned j = 0; j < controls; j++) if (ctrl_pa[j] == frame) return false;
				if (!record) {
					if (p->frame[n] != frame) return false;
				} else if (pass) {
					for (unsigned j = 0; j < n; j++) {
						if (p->frame[j] != frame) continue;
						__builtin_memset(p->frame, 0, sizeof(p->frame));
						return false;
					}
					p->frame[n] = frame;
				}
			}
		}
	}
	return true;
}

static bool
venus_pool_plan(struct venus_pool *p, const struct venus_session *s)
{
	uint32_t inputs = s->config.inputs, outputs = s->config.outputs;
	if (inputs < 4 || outputs < 4 || inputs > 32 || outputs > 32 ||
	    inputs + outputs > s->count || s->count > VENUS_SESSION_SLOTS) return false;
	uint64_t next = VENUS_POOL_FIRST + VP_PAGE;
	uint32_t used = 0;
	bool have_cp = false;
	for (unsigned i = 0; i < s->count; i++) {
		const struct venus_slot *slot = &s->slot[i];
		unsigned type = slot->type;
		if (i < inputs) {
			if (type != VENUS_HFI_INPUT) return false;
		} else if (i < inputs + outputs) {
			if (type != VENUS_HFI_OUTPUT) return false;
		} else if (type != VENUS_HFI_PERSIST && type != VENUS_HFI_PERSIST_1 &&
		    type != VENUS_HFI_SCRATCH && type != VENUS_HFI_SCRATCH_1 &&
		    type != VENUS_HFI_SCRATCH_2) return false;
		uint32_t align = slot->alignment, size = slot->minimum_bytes;
		if (slot->iova || slot->bytes || slot->pending.word[0] || !size ||
		    align < VP_PAGE || (align & (align-1)) || slot->contiguous > 1)
			return false;
		if (s->cp_persist && type == VENUS_HFI_PERSIST_1) return false;
		if (s->cp_persist && type == VENUS_HFI_PERSIST) {
			if (have_cp || size > VENUS_CP_BYTES || (VENUS_CP_IOVA & (align-1))) return false;
			p->slot[i] = (struct venus_pool_slot){UINT32_MAX, VENUS_CP_IOVA, VENUS_CP_BYTES};
			have_cp = true;
			continue;
		}
		if (size > p->bytes) return false;
		if (type == VENUS_HFI_INPUT && size < VENUS_HFI_NV12_BYTES) size = VENUS_HFI_NV12_BYTES;
		size = (size + VP_PAGE - 1) & ~(VP_PAGE - 1u);
		next = (next + align - 1) & ~((uint64_t)align - 1);
		/* One unmapped page before the first slot and after every slot.
		 * Alignment gaps and unused tail pages have no descriptors. */
		if (next + size + VP_PAGE > VENUS_POOL_END || size > p->bytes - used) return false;
		if (slot->contiguous) {
			uint64_t first = venus_pool_pa(p, VP_RAM_FRAME, used);
			for (unsigned off = VP_PAGE; off < size; off += VP_PAGE)
				if (venus_pool_pa(p, VP_RAM_FRAME, used + off) != first + off) return false;
		}
		p->slot[i] = (struct venus_pool_slot){used, (uint32_t)next, size};
		used += size;
		next += size + VP_PAGE;
	}
	if (s->cp_persist != have_cp) return false;
	p->used = used;
	p->count = s->count;
	return true;
}

/* The first 16 KiB use venus_uc_build's exact layout. The first pool
 * pages share the second UC leaf, starting after its first 256 entries.
 * Check every descriptor, including all holes, before binding. */
static bool
venus_pool_descriptors(struct venus_pool *p, bool build)
{
	uint64_t *table = p->table;
	const uint64_t attr = 0x60000000000e43ull; /* same RW/XN attributes as UC */
	const unsigned l2 = (VENUS_IOVA_FIRST >> 21) & 511;
	/* Only NS slots are ordered by IOVA. Check the external slot before
	 * skipping it in the leaf walk, including when rechecking for bind. */
	if (p->count != p->staged.count || p->count > VENUS_SESSION_SLOTS) return false;
	for (unsigned i = 0; i < p->count; i++) {
		const struct venus_pool_slot *v = &p->slot[i];
		if (p->staged.cp_persist && p->staged.slot[i].type == VENUS_HFI_PERSIST) {
			if (v->offset != UINT32_MAX || v->iova != VENUS_CP_IOVA ||
			    v->bytes != VENUS_CP_BYTES) return false;
		} else if (v->offset >= p->bytes || !v->bytes || v->bytes > p->bytes - v->offset ||
		    v->iova < VENUS_POOL_FIRST || v->iova > VENUS_POOL_END - v->bytes) return false;
	}
	unsigned slot = 0;
	for (unsigned page = 0; page < VP_LEAVES * 512; page++) {
		unsigned off = page * VP_PAGE;
		uint32_t iova = VENUS_IOVA_FIRST + off;
		uint64_t entry = 0;
		if (off < VENUS_HFI_SHARED_BYTES) {
			entry = venus_pool_pa(p, VP_UC_FRAME, off) | attr;
		} else {
			while (slot < p->count && (p->slot[slot].offset == UINT32_MAX ||
			    iova >= p->slot[slot].iova + p->slot[slot].bytes)) slot++;
			if (slot < p->count && iova >= p->slot[slot].iova) {
				unsigned pos = p->slot[slot].offset + iova - p->slot[slot].iova;
				if (pos >= p->bytes) return false;
				entry = venus_pool_pa(p, VP_RAM_FRAME, pos) | attr;
				if (build) table[1024+page] = entry;
			}
		}
		if (table[1024+page] != entry) return false;
	}
	for (unsigned i = 0; i < 512; i++) {
		uint64_t root = i == 0 ? venus_pool_pa(p, 0, VP_PAGE) | 3 : 0;
		uint64_t link = 0;
		if (i >= l2 && i < l2 + VP_LEAVES) {
			unsigned leaf = i-l2;
			for (unsigned k = 0; k < 512; k++) {
				if (table[1024 + leaf*512 + k]) {
					link = venus_pool_pa(p, 0, (2+leaf)*VP_PAGE) | 3;
					break;
				}
			}
			if (build && leaf >= 2) table[512+i] = link;
		}
		if (table[i] != root || table[512+i] != link) return false;
	}
	return true;
}

static void
venus_pool_wipe(void *base, size_t length, venus_pool_flush flush)
{
	__builtin_memset(base, 0, length);
	flush((uintptr_t)base, (uintptr_t)base + length);
}

/* Fresh, private zero table. ram may contain stale data. UC already belongs
 * to the session. On success retain all storage through detached release. */
static inline int
venus_pool_prepare(struct venus_pool *p, struct venus_session *s, uint64_t *table,
    uint8_t *ram, uint32_t bytes, venus_uc_phys resolve, venus_pool_flush flush)
{
	if (!p || !s || p->self || !resolve || !flush || !bytes ||
	    bytes > VENUS_POOL_MAX_BYTES || bytes % VP_HOST || s->state != VENUS_BIND ||
	    s->bound || s->expected || s->config.queues_iova != VENUS_IOVA_FIRST ||
	    s->hfi.iova != VENUS_IOVA_FIRST || !s->config.session) return VENUS_HFI_INVALID;
	if (!venus_pool_frames(p, s, table, ram, bytes, resolve, true)) return VENUS_HFI_INVALID;
	for (unsigned i = 0; i < VENUS_POOL_TABLE_BYTES / 8; i++) {
		if (!table[i]) continue;
		__builtin_memset(p, 0, sizeof(*p));
		return VENUS_HFI_INVALID;
	}
	p->bytes = bytes;
	if (!venus_pool_plan(p, s)) {
		__builtin_memset(p, 0, sizeof(*p));
		return VENUS_HFI_UNSUPPORTED;
	}
	p->table = table;
	p->ram = ram;
	p->resolve = resolve;
	p->flush = flush;
	p->session = s;
	__builtin_memcpy(&p->staged, s, sizeof(*s));
	p->bound = false;
	if (venus_uc_build(table, (uint8_t *)s->hfi.base, resolve) != VENUS_HFI_SHARED_BYTES / VP_PAGE ||
	    !venus_pool_descriptors(p, true)) {
		venus_pool_wipe(table, VENUS_POOL_TABLE_BYTES, flush);
		__builtin_memset(p, 0, sizeof(*p));
		return VENUS_HFI_CORRUPT;
	}
	venus_pool_wipe(ram, bytes, flush);
	flush((uintptr_t)table, (uintptr_t)table + VENUS_POOL_TABLE_BYTES);
	p->self = p;
	return VENUS_HFI_OK;
}

/* Call only after the owner has installed this exact root and synchronized
 * the SMMU. Use the real session binder on a private copy for atomic commit. */
static inline int
venus_pool_bind(struct venus_pool *p, struct venus_session *s)
{
	if (!p || !s || p->self != p || p->session != s || p->bound ||
	    p->count != s->count || p->count > VENUS_SESSION_SLOTS ||
	    __builtin_memcmp(s, &p->staged, sizeof(*s))) return VENUS_HFI_INVALID;
	if (!venus_pool_frames(p, s, p->table, p->ram, p->bytes, p->resolve, false) ||
	    !venus_pool_descriptors(p, false)) return VENUS_HFI_CORRUPT;
	for (unsigned i = 0; i < p->count; i++) {
		int rc = venus_session_bind(&p->staged, i, p->slot[i].iova, p->slot[i].bytes);
		if (rc) return rc;
	}
	if (p->staged.state != VENUS_OUTPUT_SIZE) return VENUS_HFI_CORRUPT;
	*s = p->staged;
	p->bound = true;
	return VENUS_HFI_OK;
}

/* Synchronize for CPU after a valid completion, and again using
 * venus_pool_sync before submitting a filled input or a recycled output.
 * The caller must not keep this pointer while firmware owns the slot. */
static inline uint8_t *
venus_pool_buffer(struct venus_pool *p, struct venus_session *s, uint32_t index, uint32_t *bytes)
{
	if (!p || !s || !bytes || p->self != p || p->session != s || !p->bound ||
	    s->hfi.base != p->staged.hfi.base || s->config.session != p->staged.config.session ||
	    index >= VENUS_SESSION_SLOTS || index >= p->count ||
	    index >= p->staged.config.inputs + p->staged.config.outputs ||
	    s->slot[index].type != p->staged.slot[index].type ||
	    p->slot[index].offset >= p->bytes || p->slot[index].bytes > p->bytes - p->slot[index].offset ||
	    s->slot[index].pending.word[0] || s->slot[index].iova != p->slot[index].iova ||
	    s->slot[index].bytes != p->slot[index].bytes ||
	    (s->state != VENUS_RUNNING && s->state != VENUS_DRAINING &&
	    s->state != VENUS_EOS && s->state != VENUS_FLUSH)) return NULL;
	*bytes = p->slot[index].bytes;
	uint8_t *va = p->ram + p->slot[index].offset;
	p->flush((uintptr_t)va, (uintptr_t)va + *bytes);
	return va;
}

static inline int
venus_pool_sync(struct venus_pool *p, struct venus_session *s, uint32_t index)
{
	uint32_t bytes;
	return venus_pool_buffer(p, s, index, &bytes) ? VENUS_HFI_OK : VENUS_HFI_INVALID;
}

/* detached attests that DMA has stopped, the stream no longer references
 * these tables and TLBI completed. It is required even for failed sessions.
 * UC and session storage remain owned and cleared by the separate HFI owner. */
static inline int
venus_pool_release(struct venus_pool *p, bool detached)
{
	if (!p || p->self != p) return VENUS_HFI_INVALID;
	if (!detached) return VENUS_HFI_AGAIN;
	/* Never wipe a different allocation after an ownership change. */
	if (!p->session || p->session->hfi.base != p->staged.hfi.base ||
	    p->session->config.session != p->staged.config.session ||
	    !venus_pool_frames(p, p->session, p->table, p->ram, p->bytes, p->resolve, false))
		return VENUS_HFI_CORRUPT;
	venus_pool_wipe(p->table, VENUS_POOL_TABLE_BYTES, p->flush);
	venus_pool_wipe(p->ram, p->bytes, p->flush);
	__builtin_memset(p, 0, sizeof(*p));
	return VENUS_HFI_OK;
}
#endif
