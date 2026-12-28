/* One non-pixel PERSIST buffer for the SM8150 AVC encoder. The Mi 9 DT
 * reserves 0x2304/0x60 for venus_sec_non_pixel. Table pages are shared
 * for read-only walks. Never access CP-owned data from HLOS. */
#ifndef CEPHEUS_VENUS_CP_H
#define CEPHEUS_VENUS_CP_H
static struct venus_cp_lease venus_persist;
static struct venus_smmu_token venus_np_token;

static bool
venus_cp_table(struct venus_cp_lease *l, bool create)
{
	_Static_assert(VENUS_CP_IOVA == 0x01000000 && VENUS_CP_BYTES == 65536 &&
	    VENUS_UC_TABLE_BYTES == 16384, "check fixed PERSIST layout");
	uint64_t *table = (uint64_t *)l->table;
	uint64_t root = l->table_pa, data = l->data_pa;
	if (l->uncertain || !table || ((l->table | root | data) & 16383) ||
	    (root < data + VENUS_CP_BYTES && data < root + VENUS_UC_TABLE_BYTES)) return false;
	for (unsigned i = 0; i < VENUS_UC_TABLE_BYTES; i += 4096)
		if (!venus_uc_pa_valid(root + i) || venus_smmu_pa(l->table + i) != root + i) return false;
	for (unsigned i = 0; i < VENUS_CP_BYTES; i += 4096)
		if (!venus_uc_pa_valid(data + i)) return false;
	for (unsigned i = 0; i < VENUS_UC_TABLE_BYTES / 8; i++) {
		uint64_t expected = 0;
		if (i == 0) expected = (root + 4096) | 3;
		if (i == 512 + (VENUS_CP_IOVA >> 21)) expected = (root + 8192) | 3;
		if (i >= 1024 && i < 1024 + VENUS_CP_BYTES / 4096)
			expected = (data + (i - 1024) * 4096u) | 0x60000000000e43ull;
		if (table[i] != (create ? 0 : expected)) return false;
		if (create) table[i] = expected;
	}
	return true;
}

/* The trusted allocator and SCM operate outside the shared SMMU lock.
 * Failure leaves either a detachable token or no published route. */
static bool
venus_cp_open(struct venus_smmu_token *ns)
{
	struct venus_cp_lease *l = &venus_persist;
	struct venus_smmu_token *t = &venus_np_token;
	if (!venus_smmu_confirm(ns) || venus_np.owner || t->generation || !venus_cp_alloc(l) ||
	    !venus_cp_table(l,true) || !venus_cp_assign(l)) return false;
	lck_mtx_lock(&darwin_smmu_lock);
	bool ok = !leaving && venus_map.active && venus_smmu_owned(&venus_map,ns) &&
	    venus_smmu_healthy(&venus_map) && venus_cp_table(l,false) &&
	    venus_smmu_install(&venus_np,t,l->table_pa) && t->bank != ns->bank && t->slot != ns->slot;
	lck_mtx_unlock(&darwin_smmu_lock);
	say("venus-cp: mapped=%u sid=0x2304 iova=%#x bytes=%u slot=%u context=%u\n",
	    (unsigned)ok, VENUS_CP_IOVA, VENUS_CP_BYTES, t->slot, t->bank);
	return ok && venus_smmu_confirm(ns);
}

static bool
venus_cp_close(void)
{
	struct venus_smmu_token *t = &venus_np_token;
	if (venus_persist.uncertain) return false;
	lck_mtx_lock(&darwin_smmu_lock);
	bool detached = t->generation ? venus_smmu_restore(&venus_np,t) : !venus_np.owner;
	lck_mtx_unlock(&darwin_smmu_lock);
	bool released = detached && venus_cp_free(&venus_persist);
	say("venus-cp: detached=%u released=%u\n", (unsigned)detached, (unsigned)released);
	return released;
}
#endif
