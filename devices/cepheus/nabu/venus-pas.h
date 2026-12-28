/* SM8150 v2, cepheus. Include after venus_stage_image() in board/camera.c.
 * One zero-initialized object per device, serialized in thread context.
 * The owner retains all leases, DMA mappings and clocks through shutdown.
 * Never populate this record from boot arguments or a survey snapshot. */
#ifndef CEPHEUS_VENUS_PAS_H
#define CEPHEUS_VENUS_PAS_H

#define VENUS_PAS_VIDEO_VAR SCM_CALL(0x0c, 8)
#define VENUS_PAS_MDT_BYTES 7020u

#ifdef VENUS_PAS_HOST_TEST
#define VENUS_PAS_TRACE(...) ((void)0)
#else
#define VENUS_PAS_TRACE(...) say("venus-pas: " __VA_ARGS__)
#endif

struct venus_pas_lease {
	uint64_t base, bytes;
	bool rx2_reserved, pas_exclusive, power_ready, pil_bw, crypto_bw;
	bool smmu_ready, cp_ranges_verified;
};

enum venus_pas_state {
	VENUS_PAS_IDLE, VENUS_PAS_INITIALIZED, VENUS_PAS_RUNNING,
	VENUS_PAS_STOP_FAILED, VENUS_PAS_UNCERTAIN
};

struct venus_pas {
	enum venus_pas_state state;
	uint64_t operation, answer, shutdown_answer;
	int status, shutdown_status;
	vm_offset_t held_metadata;
};

/* The board owns the outer sleepable lock. Record the single PAS 9 client
 * across calls too, including a failed teardown or a lost SMC session. */
static struct venus_pas *venus_pas_owner;

static inline bool
venus_pas_idle(const struct venus_pas *p)
{
	return p && !venus_pas_owner && p->state == VENUS_PAS_IDLE && !p->held_metadata;
}

static inline bool
venus_pas_ready(const struct venus_pas_lease *l)
{
	_Static_assert(CEPH_VENUS_PAS == 9 && CEPH_VENUS_PIL_BASE == 0x97600000 &&
	    CEPH_VENUS_PIL_BYTES == 0x500000 && VENUS_IOVA_FIRST == 0x25800000,
	    "Review PIL reservation, PAS ID and secure video layout");
	if (!l || l->base != CEPH_VENUS_PIL_BASE || l->bytes != CEPH_VENUS_PIL_BYTES ||
	    !l->rx2_reserved || !l->pas_exclusive || !l->power_ready || !l->pil_bw ||
	    !l->crypto_bw || !l->smmu_ready || !l->cp_ranges_verified)
		return false;
	for (uint64_t pa = l->base; pa < l->base + l->bytes; pa += PAGE_SIZE)
		if (pmap_valid_page((ppnum_t)(pa >> PAGE_SHIFT))) return false;
	return true;
}

/* The board's scm.h has only three argument registers. This particular
 * standard SCM request also needs x5. No general fourth-argument interface.
 * venus_hfi.c __protect_cp_mem(), non-secure and secure_non_pixel_cb.
 * Preserve the interrupted-call token in x6 exactly as darwin_scm_once(). */
#ifndef VENUS_PAS_HOST_TEST
static inline int
venus_pas_protect_once(uint64_t *answer)
{
#if defined(__arm64__) || defined(__aarch64__)
	uint64_t session = 0;
	for (uint32_t i = 0; i < SCM_RESUMES_MOST; i++) {
		register uint64_t x0 __asm__("x0") = i ? SCM_INTERRUPTED : SCM_64 | SCM_SIP | VENUS_PAS_VIDEO_VAR;
		register uint64_t x1 __asm__("x1") = 4;
		register uint64_t x2 __asm__("x2") = 0;
		register uint64_t x3 __asm__("x3") = VENUS_IOVA_FIRST;
		register uint64_t x4 __asm__("x4") = 0x01000000u;
		register uint64_t x5 __asm__("x5") = 0x24800000u;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4),
		    "+r" (x5), "+r" (x6), "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13",
		    "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			*answer = x1;
			return (int32_t)x0;
		}
	}
#else
	(void)answer;
#endif
	return SCM_GAVE_UP;
}
#endif

/* A non-returning interrupted session is not an ordinary failure. Neither
 * issue another SMC nor release its arguments or device until recovery. */
static inline bool
venus_pas_result(struct venus_pas *p, uint64_t expected)
{
	VENUS_PAS_TRACE("op=%#llx rc=%d result=%#llx expected=%llu\n", (unsigned long long)p->operation,
	    p->status, (unsigned long long)p->answer, (unsigned long long)expected);
	if (p->status == SCM_GAVE_UP) p->state = VENUS_PAS_UNCERTAIN;
	return p->status == 0 && p->answer == expected;
}

static inline bool
venus_pas_available(struct venus_pas *p)
{
	/* IS_SUPPORTED stays in venus_survey(). It neither establishes ownership
	 * nor authenticates an image. Query the actual required SCM entry points. */
	const uint64_t operations[] = { SCM_PAS_INIT_IMAGE,
	    SCM_PAS_MEM_SETUP, SCM_PAS_AUTH_AND_RESET, SCM_PAS_SHUTDOWN, VENUS_PAS_VIDEO_VAR };
	for (unsigned i = 0; i < sizeof(operations) / sizeof(*operations); i++) {
		p->operation = operations[i];
		p->answer = ~0ull;
		p->status = darwin_scm_call(SCM_FAST | SCM_64 | SCM_SIP | SCM_IS_CALL_AVAILABLE,
		    SCM_ONE_VALUE, SCM_SIP | operations[i], 0, 0, &p->answer);
		if (!venus_pas_result(p, 1)) return false;
	}
	return true;
}

static inline bool
venus_pas_stop(struct venus_pas *p)
{
	if (!p || p->state == VENUS_PAS_UNCERTAIN) return false;
	if (venus_pas_idle(p)) return true;
	if (venus_pas_owner != p || (p->state != VENUS_PAS_INITIALIZED &&
	    p->state != VENUS_PAS_RUNNING && p->state != VENUS_PAS_STOP_FAILED)) return false;
	VENUS_PAS_TRACE("shutdown=begin\n");
	p->shutdown_answer = ~0ull;
	p->shutdown_status = darwin_scm_call(SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN,
	    SCM_ONE_VALUE, CEPH_VENUS_PAS, 0, 0, &p->shutdown_answer);
	if (p->shutdown_status || p->shutdown_answer) {
		p->state = p->shutdown_status == SCM_GAVE_UP ? VENUS_PAS_UNCERTAIN : VENUS_PAS_STOP_FAILED;
		return false;
	}
	if (p->held_metadata) {
		vm_size_t size = round_page(VENUS_PAS_MDT_BYTES);
		darwin_cache_invalidate(p->held_metadata, p->held_metadata + size);
		kmem_free(kernel_map, p->held_metadata, size);
		p->held_metadata = 0;
	}
	p->state = VENUS_PAS_IDLE;
	venus_pas_owner = NULL;
	return true;
}

/* MEM_SETUP has succeeded. Use a removable write-combining mapping without
 * any cached aliases. Include the zero-filled gaps, BSS and last partial
 * page, then drop the CPU mapping before TrustZone authenticates the image. */
static inline bool
venus_pas_copy(const uint32_t *source)
{
	vm_offset_t addr = ml_io_map_unmappable(CEPH_VENUS_PIL_BASE, CEPH_VENUS_PIL_BYTES, VM_WIMG_WCOMB);
	if (!addr) return false;
	volatile uint32_t *dest = (volatile uint32_t *)addr;
	const unsigned words = CEPH_VENUS_PIL_BYTES / sizeof(*dest);
	for (unsigned i = 0; i < words; i++) dest[i] = source[i];
	darwin_barrier();
	unsigned i;
	for (i = 0; i < words && dest[i] == source[i]; i++) {}
	darwin_barrier();
	ml_io_unmap(addr, CEPH_VENUS_PIL_BYTES);
	return i == words;
}

static inline bool
venus_pas_start(struct venus_pas *p, const struct venus_pas_lease *lease)
{
	if (!venus_pas_idle(p) || !venus_pas_ready(lease)) return false;
	*p = (struct venus_pas){ 0 };
	if (!venus_pas_available(p)) {
		if (p->state == VENUS_PAS_UNCERTAIN) venus_pas_owner = p;
		return false;
	}

	const vm_size_t size = round_page(VENUS_PAS_MDT_BYTES);
	vm_offset_t staging = 0, meta = 0;
	uint64_t bytes = 0;
	uint32_t total = 0;
	const uint8_t *mdt = darwin_wifi_file("venus.mdt", &bytes);
	if (!mdt || bytes != VENUS_PAS_MDT_BYTES ||
	    kmem_alloc(kernel_map, &staging, CEPH_VENUS_PIL_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return false;
	if (kmem_alloc_contig(kernel_map, &meta, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) goto done;
	memcpy((void *)meta, mdt, VENUS_PAS_MDT_BYTES);
	if (!venus_stage_image((uint8_t *)staging, &total) || total != 1099864 ||
	    memcmp((const void *)meta, mdt, VENUS_PAS_MDT_BYTES)) goto done;
	uint64_t pa = kvtophys(meta);
	if (!pa || (pa & PAGE_MASK) || pa > (1ull << 36) - size ||
	    (pa < lease->base + lease->bytes && pa + size > lease->base)) goto done;
	for (vm_size_t off = PAGE_SIZE; off < size; off += PAGE_SIZE)
		if (kvtophys(meta + off) != pa + off) goto done;
	venus_pas_owner = p;
	darwin_cache_flush(meta, meta + size);
	p->operation = SCM_PAS_INIT_IMAGE;
	p->answer = ~0ull;
	p->status = darwin_scm_call(SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER,
	    CEPH_VENUS_PAS, pa, 0, &p->answer);
	if (!venus_pas_result(p, 0)) goto done;
	p->state = VENUS_PAS_INITIALIZED;
	p->operation = SCM_PAS_MEM_SETUP;
	p->answer = ~0ull;
	p->status = darwin_scm_call(SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES,
	    CEPH_VENUS_PAS, lease->base, lease->bytes, &p->answer);
	if (!venus_pas_result(p, 0) || !venus_pas_copy((const uint32_t *)staging)) goto done;
	VENUS_PAS_TRACE("image copied bytes=%u auth=begin\n", total);
	p->operation = SCM_PAS_AUTH_AND_RESET;
	p->answer = ~0ull;
	p->status = darwin_scm_call(SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET,
	    SCM_ONE_VALUE, CEPH_VENUS_PAS, 0, 0, &p->answer);
	if (!venus_pas_result(p, 0)) goto done;
	p->operation = VENUS_PAS_VIDEO_VAR;
	p->answer = ~0ull;
	p->status = SCM_BUSY;
	for (unsigned i = 0; i < SCM_BUSY_TRIES && p->status == SCM_BUSY; i++) {
		if (i) delay_for_interval(SCM_BUSY_WAIT_MS, NSEC_PER_MSEC);
		p->status = venus_pas_protect_once(&p->answer);
	}
	if (venus_pas_result(p, 0)) p->state = VENUS_PAS_RUNNING;
done:
	if (p->state == VENUS_PAS_INITIALIZED) (void)venus_pas_stop(p);
	if (p->state == VENUS_PAS_IDLE) venus_pas_owner = NULL;
	if (meta && (p->state == VENUS_PAS_UNCERTAIN || p->state == VENUS_PAS_STOP_FAILED))
		p->held_metadata = meta;
	else if (meta) {
		darwin_cache_invalidate(meta, meta + size);
		kmem_free(kernel_map, meta, size);
	}
	kmem_free(kernel_map, staging, CEPH_VENUS_PIL_BYTES);
	return p->state == VENUS_PAS_RUNNING;
}

#endif
