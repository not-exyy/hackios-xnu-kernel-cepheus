/* Include after venus-session, venus-pas.h and venus-boot.h. A single
 * serialized owner holds PAS, the stream, clocks and the transport from
 * boot through session teardown. No SYS_INIT, hardware kick or allocation
 * here. The caller must service *kick on success, then drain DBG separately.
 *
 * A cache maintenance protocol suitable for a one-shot boot is insufficient
 * for a continuing session. CMD payload and DBG indices share a cache line.
 * The allocator's callback must attest that this exact wired allocation is
 * mapped at VENUS_IOVA_FIRST under t, has no aliases and has been coherent
 * or uncached on the CPU since prepare. A normal cached kmem_alloc on a
 * non-coherent machine cannot satisfy this contract. Never accept a boot
 * argument as proof. Keep all host state disjoint from DMA storage. */
#ifndef CEPHEUS_VENUS_ADOPT_H
#define CEPHEUS_VENUS_ADOPT_H

typedef bool (*venus_adopt_confirm)(const struct venus_smmu_token *t,
    const volatile uint32_t *uc, uint32_t bytes);

static bool
venus_adopt_owner(const struct venus_boot *b, const struct venus_smmu_token *t,
    const struct venus_pas *p, venus_adopt_confirm shared)
{
	return !leaving && b->owner == t && t->generation && b->generation == t->generation &&
	    venus_pas_owner == p && p->state == VENUS_PAS_RUNNING &&
	    p->operation == VENUS_PAS_VIDEO_VAR && !p->status && !p->answer &&
	    b->ic && b->cs && b->wrapper && b->touched && b->prepared && b->started &&
	    b->ready && b->sent && b->done &&
	    (b->status & 0xff) == 1 && !(b->irq & VB_WATCHDOG) &&
	    b->hfi.iova == VENUS_IOVA_FIRST && !b->next[VENUS_HFI_CMD] &&
	    venus_smmu_confirm(t) && shared(t, b->hfi.base, VENUS_HFI_SHARED_BYTES) && !leaving;
}

enum {
	VA_HEADER = 72, VA_STRIDE = 14, VA_RX = 8, VA_TX = 9, VA_READ = 12, VA_WRITE = 13
};
_Static_assert(VA_HEADER + VA_READ == VB_CMD_READ && VA_HEADER + VA_WRITE == VB_CMD_WRITE &&
    VA_HEADER + VA_STRIDE + VA_WRITE == VB_MSG_WRITE &&
    VA_HEADER + 2 * VA_STRIDE + VA_WRITE == VB_DBG_WRITE &&
    VA_HEADER + 3 * VA_STRIDE == VB_DATA, "Review Venus queue handoff layout");

/* Boot has published exactly one command. Its RX consumer cursors are
 * private. Neither RX ring can wrap with a shared read index of zero. */
static bool
venus_adopt_table(const struct venus_boot *b, uint32_t end[3])
{
	const volatile uint32_t *p = b->hfi.base;
	if (p[0] || p[1] != VENUS_HFI_TABLE_BYTES || p[2] != VA_HEADER * 4 ||
	    p[3] != VA_STRIDE * 4 || p[4] != 3 || p[5] != 3 || p[6] || p[7]) return false;
	for (unsigned i = 0; i < 3; i++) {
		const volatile uint32_t *q = p + VA_HEADER + VA_STRIDE * i;
		if (q[0] != 1 || q[1] != VENUS_IOVA_FIRST + VENUS_HFI_TABLE_BYTES +
		    i * VENUS_HFI_RING_BYTES || q[2] != (0x01010000u | i) || q[3] != VB_WORDS ||
		    q[4] || q[5] || q[6] != 1 || q[7] != 1 || q[VA_RX] > 1 || q[VA_TX] > 1 ||
		    q[VA_READ] != (i == VENUS_HFI_CMD ? 3u : 0u)) return false;
		end[i] = q[VA_WRITE];
		if (end[i] >= VB_WORDS || end[i] < b->next[i]) return false;
	}
	darwin_barrier();
	return end[VENUS_HFI_CMD] == 3 && p[VB_DATA] == 12 && p[VB_DATA + 1] == 0x10001 &&
	    p[VB_DATA + 2] == 1;
}

/* Revalidate the actual consumed prefix before publishing either cursor.
 * b->rx alone may contain a trailing SYS_IDLE. Never trust a count or skip
 * an event, a second ACK, a malformed packet, or a partial last packet. */
static bool
venus_adopt_prefix(struct venus_boot *b, unsigned id)
{
	const volatile uint32_t *data = b->hfi.base + VB_DATA + id * VB_WORDS;
	uint32_t n = b->next[id], at = 0, count = 0;
	bool ack = false;
	while (at < n) {
		uint32_t bytes = data[at];
		if (bytes < 8 || (bytes & 3) || bytes > sizeof(b->rx) || bytes / 4 > n - at)
			return false;
		b->rx[0] = bytes;
		for (unsigned i = 1; i < bytes / 4; i++) b->rx[i] = data[at + i];
		struct venus_hfi_reply r;
		if (venus_hfi_decode(&r, b->rx, bytes) || r.error) return false;
		if (id == VENUS_HFI_DBG) {
			if (r.type != VENUS_HFI_SYS_DEBUG) return false;
		} else if (r.type != VENUS_HFI_SYS_IDLE) {
			if (r.type != VENUS_HFI_SYS_INIT_DONE || ack || r.session ||
			    bytes != b->ack_bytes || r.encoder_mask != b->encoder_mask ||
			    !(r.encoder_mask & VENUS_HFI_H264)) return false;
			ack = true;
		}
		at += bytes / 4;
		count++;
	}
	return id == VENUS_HFI_DBG ? count == b->debug : ack && count == b->messages;
}

/* The destination must be fresh, zeroed and outside the kernel stack.
 * Call once after a successful venus_boot_start and a healthy boot poll.
 * On failure do not step the session. Follow normal PAS shutdown and
 * quiescence rules. On success the next command is SESSION_INIT (OPEN). */
static inline int
venus_session_adopt(struct venus_session *s, struct venus_boot *b,
    const struct venus_smmu_token *t, const struct venus_pas *p,
    const struct venus_session_config *cfg, venus_adopt_confirm shared, uint32_t *kick)
{
	if (!s || !b || !t || !p || !cfg || !shared || !kick ||
	    (uintptr_t)s % __alignof__(*s) || (uintptr_t)b % __alignof__(*b) ||
	    (uintptr_t)t % __alignof__(*t) || (uintptr_t)p % __alignof__(*p) ||
	    (uintptr_t)cfg % __alignof__(*cfg) || (uintptr_t)kick % __alignof__(*kick) ||
	    !b->hfi.base || ((uintptr_t)b->hfi.base & (VB_PAGE - 1))) return VENUS_HFI_INVALID;
	const uintptr_t start[] = {(uintptr_t)b->hfi.base, (uintptr_t)b, (uintptr_t)t,
	    (uintptr_t)p, (uintptr_t)s, (uintptr_t)cfg, (uintptr_t)kick};
	const uintptr_t bytes[] = {VENUS_HFI_SHARED_BYTES, sizeof(*b), sizeof(*t),
	    sizeof(*p), sizeof(*s), sizeof(*cfg), sizeof(*kick)};
	for (unsigned i = 0; i < sizeof(start) / sizeof(*start); i++) {
		if (start[i] > UINTPTR_MAX - bytes[i]) return VENUS_HFI_INVALID;
		for (unsigned j = 0; j < i; j++)
			if (start[i] < start[j] + bytes[j] && start[j] < start[i] + bytes[i])
				return VENUS_HFI_INVALID;
	}
	*kick = 0;
	if (s->state != VENUS_NEW || s->hfi.base || s->expected || s->count || s->bound ||
	    !venus_adopt_owner(b, t, p, shared)) return VENUS_HFI_INVALID;
	if (b->error || !b->ack_bytes || !b->messages) return VENUS_HFI_CORRUPT;
	if (!(b->encoder_mask & VENUS_HFI_H264)) return VENUS_HFI_UNSUPPORTED;
	uint32_t first[3], end[3];
	if (!venus_adopt_table(b, first) || !venus_adopt_prefix(b, VENUS_HFI_DBG) ||
	    !venus_adopt_prefix(b, VENUS_HFI_MSG)) return VENUS_HFI_CORRUPT;
	if (!venus_adopt_owner(b, t, p, shared)) return VENUS_HFI_INVALID;
	if (!venus_adopt_table(b, end) || end[VENUS_HFI_MSG] < first[VENUS_HFI_MSG] ||
	    end[VENUS_HFI_DBG] < first[VENUS_HFI_DBG]) return VENUS_HFI_CORRUPT;
	int rc = venus_session_init(s, &b->hfi, cfg); /* Host state only. */
	if (rc) return rc;

	/* Publish only packets already consumed by boot. Leave arrivals for
	 * venus_session_step and the DBG reader. Mirror venus_hfi_receive's
	 * notification protocol and coalesce the two doorbell requests. */
	b->next[VENUS_HFI_CMD] = 3; /* One-shot transfer, even after ring wrap. */
	darwin_barrier();
	for (unsigned i = VENUS_HFI_MSG; i <= VENUS_HFI_DBG; i++) {
		volatile uint32_t *q = b->hfi.base + VA_HEADER + i * VA_STRIDE;
		if (!b->next[i]) continue;
		q[VA_RX] = i == VENUS_HFI_MSG && b->next[i] == end[i];
		q[VA_READ] = b->next[i];
		darwin_barrier();
		*kick |= q[VA_TX] == 1;
	}
	/* Same transition as vs_on_message for the validated SYS_INIT_DONE. */
	s->state = VENUS_OPEN;
	return VENUS_HFI_OK;
}
#endif
