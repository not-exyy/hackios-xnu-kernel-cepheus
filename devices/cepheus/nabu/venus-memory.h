/* One serialized VIDC owner. A partial failure never returns pages while
 * DMA can reach them. Only the backing allocation can outlive a session. */
#ifndef CEPHEUS_VENUS_MEMORY_H
#define CEPHEUS_VENUS_MEMORY_H
static struct venus_pool venus_buffers;
static vm_offset_t venus_pages, venus_data;

/* Camera preview fragments RAM. On Mi 9 the second 32 MiB contiguous
 * allocation failed at BIND, after PAS had already started. Reserve both
 * allocations once per app worker, before any firmware or SMMU operation.
 * The detached pool is wiped and its mappings rebuilt for every movie. */
static struct {
	vm_offset_t pages, data;
} venus_reserve;

static bool
venus_worker_reserve(void)
{
	if (venus_reserve.pages || venus_reserve.data || venus_pages || venus_data || venus_buffers.self)
		return false;
	vm_offset_t pages = 0, data = 0;
	if (kmem_alloc(kernel_map, &pages, VENUS_POOL_TABLE_BYTES,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("venus-memory: table allocation failed before PAS\n");
		return false;
	}
	if (kmem_alloc_contig(kernel_map, &data, VENUS_POOL_MAX_BYTES, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		kmem_free(kernel_map, pages, VENUS_POOL_TABLE_BYTES);
		say("venus-memory: contiguous allocation failed before PAS\n");
		return false;
	}
	venus_reserve.pages = pages;
	venus_reserve.data = data;
	say("venus-memory: worker reserve=%u table=%u\n", VENUS_POOL_MAX_BYTES, VENUS_POOL_TABLE_BYTES);
	return true;
}

static void
venus_worker_release(void)
{
	/* Only after a clean survey return and with admission revoked. */
	kmem_free(kernel_map, venus_reserve.data, VENUS_POOL_MAX_BYTES);
	kmem_free(kernel_map, venus_reserve.pages, VENUS_POOL_TABLE_BYTES);
	venus_reserve.data = venus_reserve.pages = 0;
	say("venus-memory: worker reserve released\n");
}

static int
venus_add_buffers(struct venus_smmu_token *t, uint64_t *active, struct venus_session *s)
{
	if (!t || !s || s->state != VENUS_BIND || venus_buffers.self || venus_pages ||
	    venus_data || leaving || !venus_smmu_confirm(t)) return VENUS_HFI_INVALID;
	say("venus-avc: reserve begin us=%llu\n", (unsigned long long)now_us());
	if (venus_app_mode) {
		if (!venus_reserve.pages || !venus_reserve.data) return VENUS_HFI_INVALID;
		venus_pages = venus_reserve.pages;
		venus_data = venus_reserve.data;
	} else {
		sleep_ms(430);
		if (kmem_alloc(kernel_map, &venus_pages, VENUS_POOL_TABLE_BYTES,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
			return VENUS_HFI_SPACE;
		/* Mi 9 query1 sets the contiguous flag on every reported slot. */
		if (kmem_alloc_contig(kernel_map, &venus_data, VENUS_POOL_MAX_BYTES, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
			return VENUS_HFI_SPACE;
	}
	say("venus-avc: reserve ready us=%llu\n", (unsigned long long)now_us());
	if (!venus_app_mode) sleep_ms(430);
	int rc = venus_publish(t, active, &venus_buffers, s, (uint64_t *)venus_pages,
	    (uint8_t *)venus_data, VENUS_POOL_MAX_BYTES);
	say("venus-avc: publish=%d slots=%u bound=%u\n", rc, s->count, s->bound);
	return rc;
}

static bool
venus_drop_buffers(uint64_t *active)
{
	if (venus_app_mode && (venus_pages || venus_data) &&
	    (venus_pages != venus_reserve.pages || venus_data != venus_reserve.data)) return false;
	if (venus_buffers.self) {
		memset(active, 0, VENUS_UC_TABLE_BYTES);
		darwin_cache_flush((uintptr_t)active, (uintptr_t)active + VENUS_UC_TABLE_BYTES);
		if (venus_pool_release(&venus_buffers, true)) return false;
	}
	if (!venus_app_mode) {
		if (venus_data) kmem_free(kernel_map, venus_data, VENUS_POOL_MAX_BYTES);
		if (venus_pages) kmem_free(kernel_map, venus_pages, VENUS_POOL_TABLE_BYTES);
	}
	venus_data = venus_pages = 0;
	return true;
}
#endif
