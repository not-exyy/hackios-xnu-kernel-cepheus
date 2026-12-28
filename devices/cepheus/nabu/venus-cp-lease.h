/* Mi 9, one sleepable camera owner. Keep the token and all clocks/votes
 * until free succeeds. Build the PTEs between alloc and assign. Publish
 * the secure bank only after assign. Free only with DMA stopped and that
 * bank detached. An uncertain transfer forbids further SCM calls or reuse.
 *
 * MiCode cepheus-q-oss 192eca8550f9, msm_smem.c:302,350,553 selects
 * CP_NON_PIXEL for encoder PERSIST even on nonsecure sessions.
 * secure_buffer.c:221-269,317, ion_secure_util.c:101-163 and
 * arm-smmu.c:2496-2538 specify the wire format and ownership transitions. */
#ifndef CEPHEUS_VENUS_CP_LEASE_H
#define CEPHEUS_VENUS_CP_LEASE_H

struct venus_cp_lease {
	vm_offset_t table;
	uint64_t table_pa, data_pa;
	bool uncertain;
};

enum {
	VCP_PAGE = 16384, VCP_DATA = 65536,
	VCP_HLOS = 3, VCP_NON_PIXEL = 11, VCP_R = 4, VCP_RW = 6, VCP_RWX = 7,
	VCP_ARGINFO = 0x1117 /* SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL) */
};
#define VCP_ASSIGN SCM_CALL(0x0c, 0x16)

/* The owner cannot pass an arbitrary range. Keep all authority and the
 * PERSIST VA private, separate from the caller and from SCM arguments. */
static struct {
	struct venus_cp_lease *owner;
	vm_offset_t table, data, args;
	uint64_t table_pa, data_pa, args_pa;
	bool shared, exclusive, uncertain;
} venus_cp_hold;

struct venus_cp_request {
	uint64_t address, bytes, pad0[6];
	uint32_t src[2], pad1[14];
	struct {
		uint32_t vmid, perm;
		uint64_t context;
		uint32_t length, unused;
	} dst[2];
	uint64_t pad2[2], extra[7];
};
_Static_assert(__builtin_offsetof(struct venus_cp_request, src) == 64 &&
    __builtin_offsetof(struct venus_cp_request, dst) == 128 &&
    __builtin_offsetof(struct venus_cp_request, extra) == 192 &&
    sizeof(struct venus_cp_request) == 248, "SCM MP_ASSIGN layout");

static bool
venus_cp_pages(vm_offset_t va, uint64_t pa, unsigned size)
{
	if (!va || !pa || ((va | pa) & (VCP_PAGE-1)) || va > UINTPTR_MAX-size ||
	    pa > (1ull << 36)-size) return false;
	for (unsigned i = 0; i < size; i += 4096) {
		if (!venus_uc_pa_valid(pa+i) || kvtophys(va+i) != pa+i) return false;
		if (i % VCP_PAGE) continue;
		ppnum_t pn = (ppnum_t)((pa+i) >> 14);
		if (!pmap_valid_page(pn) || pmap_cache_attributes(pn) != VM_WIMG_DEFAULT) return false;
	}
	return true;
}

static bool
venus_cp_valid(const struct venus_cp_lease *l)
{
	if (!l || l != venus_cp_hold.owner || venus_cp_hold.uncertain || l->uncertain ||
	    l->table != venus_cp_hold.table || l->table_pa != venus_cp_hold.table_pa ||
	    l->data_pa != venus_cp_hold.data_pa) return false;
	/* Never translate or touch the PERSIST VA while CP owns it. */
	return venus_cp_pages(l->table, l->table_pa, VCP_PAGE) &&
	    venus_cp_pages(venus_cp_hold.args, venus_cp_hold.args_pa, VCP_PAGE) &&
	    (venus_cp_hold.exclusive || venus_cp_pages(venus_cp_hold.data, l->data_pa, VCP_DATA));
}

static bool
venus_cp_alloc(struct venus_cp_lease *l)
{
	if (!l || l->table || l->table_pa || l->data_pa || l->uncertain || venus_cp_hold.owner ||
	    leaving || PAGE_SHIFT != 14 || PAGE_SIZE != VCP_PAGE) return false;
	vm_offset_t va[3] = {0};
	uint64_t pa[3];
	const unsigned size[] = { VCP_PAGE, VCP_DATA, VCP_PAGE };
	unsigned n = 0;
	for (unsigned i = 0; i < 3; i++) {
		if (kmem_alloc_contig(kernel_map, &va[i], size[i], PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) goto fail;
		n++;
		pa[i] = kvtophys(va[i]);
		if (!venus_cp_pages(va[i], pa[i], size[i])) goto fail;
		for (unsigned j = 0; j < i; j++) {
			if ((pa[i] < pa[j] + size[j] && pa[j] < pa[i] + size[i]) ||
			    (va[i] < va[j] + size[j] && va[j] < va[i] + size[i])) goto fail;
		}
	}
	venus_cp_hold.owner = l;
	venus_cp_hold.table = va[0];
	venus_cp_hold.data = va[1];
	venus_cp_hold.args = va[2];
	venus_cp_hold.table_pa = pa[0];
	venus_cp_hold.data_pa = pa[1];
	venus_cp_hold.args_pa = pa[2];
	*l = (struct venus_cp_lease){va[0], pa[0], pa[1], false};
	return true;
fail:
	while (n) {
		n--;
		kmem_free(kernel_map, va[n], size[n]);
	}
	return false;
}

/* This call alone requires a physical argument vector in x5. Preserve
 * x6 on preemption exactly as darwin_scm_once does. */
static int
venus_cp_once(uint64_t *answer)
{
	const uint64_t pa = venus_cp_hold.args_pa;
	uint64_t session = 0;
	for (unsigned i = 0; i < SCM_RESUMES_MOST; i++) {
		uint64_t fn = i ? SCM_INTERRUPTED : SCM_64 | SCM_SIP | VCP_ASSIGN;
#ifdef VENUS_CP_HOST_TEST
		int status = venus_cp_mock_smc(fn, VCP_ARGINFO, pa, 16, pa+64, pa+192, &session, answer);
		if (status != SCM_INTERRUPTED) return status;
#elif defined(__arm64__) || defined(__aarch64__)
		register uint64_t x0 __asm__("x0") = fn;
		register uint64_t x1 __asm__("x1") = VCP_ARGINFO;
		register uint64_t x2 __asm__("x2") = pa;
		register uint64_t x3 __asm__("x3") = 16;
		register uint64_t x4 __asm__("x4") = pa+64;
		register uint64_t x5 __asm__("x5") = pa+192;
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
#else
		(void)fn; (void)session; (void)pa; (void)answer;
		break;
#endif
	}
	return SCM_GAVE_UP;
}

static bool
venus_cp_change(bool table, bool grant)
{
	struct venus_cp_lease *l = venus_cp_hold.owner;
	bool *held = table ? &venus_cp_hold.shared : &venus_cp_hold.exclusive;
	if (!venus_cp_valid(l) || *held == grant) return false;
	vm_offset_t va = venus_cp_hold.args;
	struct venus_cp_request *q = (void *)va;
	memset(q, 0, sizeof(*q));
	q->address = table ? venus_cp_hold.table_pa : venus_cp_hold.data_pa;
	q->bytes = table ? VCP_PAGE : VCP_DATA;
	q->src[0] = grant || table ? VCP_HLOS : VCP_NON_PIXEL;
	if (!grant && table) q->src[1] = VCP_NON_PIXEL;
	q->dst[0].vmid = grant && !table ? VCP_NON_PIXEL : VCP_HLOS;
	q->dst[0].perm = grant ? VCP_RW : VCP_RWX;
	if (grant && table) {
		q->dst[1].vmid = VCP_NON_PIXEL;
		q->dst[1].perm = VCP_R;
	}
	q->extra[0] = !grant && table ? 8 : 4;
	q->extra[1] = venus_cp_hold.args_pa + 128;
	q->extra[2] = grant && table ? 48 : 24;
	darwin_cache_flush(va, va + VCP_PAGE);
	uint64_t answer = ~0ull;
	int status = SCM_BUSY;
	for (unsigned i = 0; i < SCM_BUSY_TRIES && status == SCM_BUSY; i++) {
		if (i) delay_for_interval(SCM_BUSY_WAIT_MS, NSEC_PER_MSEC);
		status = venus_cp_once(&answer);
	}
	darwin_barrier();
	/* Only an explicit BUSY guarantees the operation never started.
	 * Even one failed range may be unusable. Pin the argument page too. */
	if (!status && !answer) *held = grant;
	else if (status != SCM_BUSY) l->uncertain = venus_cp_hold.uncertain = true;
	say("venus-cp: table=%u grant=%u rc=%d answer=%#llx uncertain=%u\n",
	    (unsigned)table, (unsigned)grant, status, (unsigned long long)answer, (unsigned)l->uncertain);
	return *held == grant && !l->uncertain;
}

static bool
venus_cp_assign(struct venus_cp_lease *l)
{
	if (leaving || !venus_cp_valid(l) || venus_cp_hold.shared || venus_cp_hold.exclusive) return false;
	uint64_t answer = ~0ull;
	int status = darwin_scm_call(SCM_FAST | SCM_64 | SCM_SIP | SCM_IS_CALL_AVAILABLE,
	    SCM_ONE_VALUE, SCM_SIP | VCP_ASSIGN, 0, 0, &answer);
	if (status == SCM_GAVE_UP) l->uncertain = venus_cp_hold.uncertain = true;
	if (status || answer != 1 || leaving) return false;
	darwin_cache_flush(l->table, l->table + VCP_PAGE);
	darwin_cache_flush(venus_cp_hold.data, venus_cp_hold.data + VCP_DATA);
	return venus_cp_change(true, true) && !leaving && venus_cp_change(false, true);
}

static bool
venus_cp_free(struct venus_cp_lease *l)
{
	if (!l || venus_cp_hold.uncertain || l->uncertain) return false;
	if (!venus_cp_hold.owner) return !l->table && !l->table_pa && !l->data_pa;
	if (!venus_cp_valid(l)) return false;
	if (venus_cp_hold.exclusive && !venus_cp_change(false, false)) return false;
	if (venus_cp_hold.shared && !venus_cp_change(true, false)) return false;
	if (!venus_cp_valid(l)) return false;
	/* No CPU access until both original HLOS ownerships are confirmed. */
	vm_offset_t va[] = { venus_cp_hold.data, venus_cp_hold.table, venus_cp_hold.args };
	const unsigned size[] = { VCP_DATA, VCP_PAGE, VCP_PAGE };
	for (unsigned i = 0; i < 3; i++) {
		darwin_cache_invalidate(va[i], va[i]+size[i]);
		memset((void *)va[i], 0, size[i]);
		darwin_cache_flush(va[i], va[i]+size[i]);
		kmem_free(kernel_map, va[i], size[i]);
	}
	memset(&venus_cp_hold, 0, sizeof(venus_cp_hold));
	*l = (struct venus_cp_lease){0};
	return true;
}
#endif
