/* One-way extension of the Mi 9 UC mapping, after venus-smmu.h and
 * venus-pool.h in camera.c. The same serialized owner holds PAS, the
 * non-coherent queue protocol, the SMMU lease and all wired allocations.
 * At VENUS_BIND no video or internal-buffer IOVA has reached firmware.
 *
 * The current 16 KiB L1/L2/L3/L3 table stays in TTBR0. The independent
 * 80 KiB pool table is a checked template. Only its last 16 L3 pages can
 * become reachable. Never point hardware at its duplicate UC hierarchy.
 * No UC contents are read, written or passed to cache maintenance here.
 */
#ifndef CEPHEUS_VENUS_PUBLISH_H
#define CEPHEUS_VENUS_PUBLISH_H

enum {
	VPUC_L2 = 512 + ((VENUS_IOVA_FIRST >> 21) & 511),
	VPUC_LEAF = 1024, VPUC_AFTER = VPUC_LEAF + VENUS_HFI_SHARED_BYTES / VP_PAGE,
	VPUC_WORDS = VENUS_UC_TABLE_BYTES / sizeof(uint64_t)
};
_Static_assert(VPUC_L2 == 812 && VPUC_AFTER == 1792 && VPUC_WORDS == 2048 &&
    VP_HOST == VENUS_UC_TABLE_BYTES && VP_LEAVES == 18,
    "Review the shared UC leaf and pool links");
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0), "64-bit PTE publication");

static inline uint64_t
venus_publish_load(const uint64_t *entry)
{
	return __atomic_load_n(entry, __ATOMIC_ACQUIRE);
}

/* Check physical separation from the live root and token BEFORE prepare
 * can zero RAM, scratch, or a new table. venus_pool_frames also checks
 * all mutual aliases among session, pool state, template, UC and RAM.
 * Subobjects on a single kernel page may share its VA, never its bytes. */
static bool
venus_publish_separate(const struct venus_smmu_token *t, uint64_t *active,
    const struct venus_pool *p, const struct venus_session *s, uint64_t *table,
    uint8_t *ram, uint32_t bytes, uint64_t root)
{
	const uintptr_t va[] = {(uintptr_t)table, (uintptr_t)ram, (uintptr_t)s->hfi.base,
	    (uintptr_t)p, (uintptr_t)s};
	const size_t len[] = {VENUS_POOL_TABLE_BYTES, bytes, VENUS_HFI_SHARED_BYTES,
	    sizeof(*p), sizeof(*s)};
	const uintptr_t mask = ~(uintptr_t)(VP_HOST - 1);
	uintptr_t token = (uintptr_t)t, first = token & mask, last = (token + sizeof(*t)-1) & mask;
	uint64_t pa1 = venus_smmu_pa(first), pa2 = venus_smmu_pa(last);
	if (!venus_uc_pa_valid(pa1) || !venus_uc_pa_valid(pa2) ||
	    (pa1 | pa2) % VP_HOST || root == pa1 || root == pa2) return false;
	for (unsigned i = 0; i < 5; i++) {
		if (!va[i] || va[i] > UINTPTR_MAX-len[i] || (i < 3 && va[i] % VP_HOST) ||
		    (va[i] < token + sizeof(*t) && token < va[i] + len[i])) return false;
		uintptr_t end = (va[i] + len[i] - 1) & mask;
		for (uintptr_t a = va[i] & mask;; a += VP_HOST) {
			uint64_t pa = venus_smmu_pa(a);
			if (!venus_uc_pa_valid(pa) || pa % VP_HOST ||
			    a == (uintptr_t)active || pa == root ||
			    (pa == pa1 && (i < 3 || a != first)) ||
			    (pa == pa2 && (i < 3 || a != last))) return false;
			if (a == end) break;
		}
	}
	return true;
}

/* Under darwin_smmu_lock. Validate the entire installed tree against
 * actual wired addresses. A non-NULL template denotes the final layout. */
static bool
venus_publish_verify(const struct venus_smmu_token *t, uint64_t root, const uint64_t *active,
    const volatile uint32_t *uc, const uint64_t *published)
{
	if (!venus_smmu_owned(&venus_map, t) || !venus_smmu_healthy(&venus_map)) return false;
	const struct venus_smmu_reg *r = venus_map.regs;
	uint64_t ttbr = (uint64_t)r[VS_TTBR0H].live << 32 | r[VS_TTBR0L].live;
	if (ttbr != (root | (uint64_t)t->bank << 48) || !(r[VS_SCTLR].live & 1) ||
	    r[VS_TTBR1H].live || r[VS_TTBR1L].live) return false;
	for (unsigned j = 0; j < VP_HOST; j += VP_PAGE)
		if (venus_smmu_pa((uintptr_t)active + j) != root + j) return false;

	for (unsigned i = 0; i < VPUC_WORDS; i++) {
		uint64_t expected = 0;
		if (!i) expected = (root + VP_PAGE) | 3;
		else if (i == VPUC_L2 || i == VPUC_L2+1)
			expected = (root + (2 + i - VPUC_L2) * VP_PAGE) | 3;
		else if (i >= VPUC_LEAF && i < VPUC_AFTER) {
			uint64_t pa = venus_smmu_pa((uintptr_t)uc + (i - VPUC_LEAF) * VP_PAGE);
			if (!venus_uc_pa_valid(pa) || (pa & ~(uint64_t)(VP_HOST-1)) == root) return false;
			expected = pa | 0x60000000000e43ull;
		} else if (published && (i >= VPUC_AFTER || (i >= VPUC_L2+2 && i < VPUC_L2+VP_LEAVES)))
			expected = published[i];
		if (venus_publish_load(&active[i]) != expected) {
			say("venus-publish: unexpected descriptor index=%u extended=%u\n", i, (unsigned)!!published);
			return false;
		}
	}
	return true;
}

/* Only invalid -> valid. One aligned, indivisible descriptor per store.
 * A concurrent nonzero entry is an ownership violation, never overwritten.
 * Flush and order each store before the next, including the last one. */
static bool
venus_publish_entry(uint64_t *entry, uint64_t value)
{
	uint64_t empty = 0;
	if (!value) return !venus_publish_load(entry);
	if ((value & 3) != 3 ||
	    !__atomic_compare_exchange_n(entry, &empty, value, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
		return false;
	darwin_cache_flush((uintptr_t)entry, (uintptr_t)(entry+1));
	darwin_barrier();
	return venus_publish_load(entry) == value;
}

/* Call instead of separate prepare/bind. Return VENUS_HFI_OK only after
 * hardware synchronization, verification and atomic host session commit.
 * If p->self is set, retain everything even on error. After quiescence and
 * successful SMMU detach clear the old 16 KiB table, then release the pool
 * before tearing down the session or its CPU view of UC. No live rollback. */
static inline int
venus_publish(struct venus_smmu_token *t, uint64_t *active, struct venus_pool *p,
    struct venus_session *s, uint64_t *table, uint8_t *ram, uint32_t bytes)
{
	if (!t || !active || !p || !s || !table || !ram || !bytes || bytes > VENUS_POOL_MAX_BYTES ||
	    bytes % VP_HOST || (uintptr_t)active % VP_HOST ||
	    (uintptr_t)active > UINTPTR_MAX - VP_HOST || PAGE_SIZE != VP_HOST ||
	    leaving || p->self || s->state != VENUS_BIND || !s->hfi.base ||
	    s->hfi.iova != VENUS_IOVA_FIRST || s->expected || s->bound) return VENUS_HFI_INVALID;
	uint64_t root = venus_smmu_pa((uintptr_t)active);
	if (!venus_uc_pa_valid(root) || root % VP_HOST) return VENUS_HFI_INVALID;

	lck_mtx_lock(&darwin_smmu_lock);
	uint64_t generation = t->generation;
	bool ready = venus_map.active && t == venus_map.owner &&
	    venus_publish_separate(t, active, p, s, table, ram, bytes, root) &&
	    venus_publish_verify(t, root, active, s->hfi.base, NULL);
	lck_mtx_unlock(&darwin_smmu_lock);
	if (!ready) return VENUS_HFI_CORRUPT;

	/* Large checks and the up-to-32 MiB pool wipe outside the shared
	 * lock. Recheck the token, stream and every live descriptor below. */
	int rc = venus_pool_prepare(p, s, table, ram, bytes, venus_smmu_pa, darwin_cache_flush);
	if (rc) return rc;
	rc = VENUS_HFI_CORRUPT;
	unsigned pages = 0, links = 0;
	lck_mtx_lock(&darwin_smmu_lock);
	if (leaving || t->generation != generation || !venus_map.active ||
	    !venus_publish_verify(t, root, active, s->hfi.base, NULL) ||
	    !venus_pool_frames(p, s, table, ram, bytes, venus_smmu_pa, false) ||
	    !venus_pool_descriptors(p, false) || __builtin_memcmp(s, &p->staged, sizeof(*s))) goto out;

	/* All leaves must be visible to the SMMU before exposing an L2 link.
	 * Retire authorization on any partial failure. The lease and snapshot
	 * remain intact so venus_smmu_detach can still do its own final TLBI. */
	venus_map.active = false;
	venus_map.sync_needed = true;
	darwin_cache_flush((uintptr_t)table + VENUS_UC_TABLE_BYTES,
	    (uintptr_t)table + VENUS_POOL_TABLE_BYTES);
	darwin_barrier();
	for (unsigned i = VPUC_AFTER; i < VPUC_WORDS; i++) {
		if (!venus_publish_entry(&active[i], table[i])) goto out;
		pages += !!table[i];
	}
	for (unsigned i = VPUC_L2+2; i < VPUC_L2+VP_LEAVES; i++) {
		if (!venus_publish_entry(&active[i], table[i])) goto out;
		links += !!table[i];
	}
	darwin_barrier();
	bool synced = venus_smmu_sync(&venus_map);
	/* sync clears this flag on success, but the eventual detach must
	 * also invalidate any translations cached after this publication. */
	venus_map.sync_needed = true;
	if (!synced || leaving || t->generation != generation ||
	    !venus_publish_verify(t, root, active, s->hfi.base, table)) goto out;
	rc = venus_pool_bind(p, s);
	if (!rc) venus_map.active = true;
out:
	say("venus-publish: generation=%llu rc=%d shared_leaf_pages=%u links=%u pool_bytes=%u bound=%u\n",
	    (unsigned long long)generation, rc, pages, links, p->used, (unsigned)p->bound);
	lck_mtx_unlock(&darwin_smmu_lock);
	return rc;
}
#endif
