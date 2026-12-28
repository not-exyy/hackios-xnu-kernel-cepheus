/* One-shot SM8150 Venus VPU5 HFI bring-up in camera.c. The owner serializes
 * all calls and holds VideoCC, power, bus votes and the SMMU lease. Prepare
 * before PAS, start after authenticated reset and CP setup. Always stop PAS
 * and drain DMA before restore, then detach the SMMU and release the rails.
 *
 * Source: MiCode 192eca8550f95c2eec58a474793d1d93fc1b3b67, msm/vidc
 * vidc_hfi_io.h, venus_hfi.c and msm_vidc_platform.c. The stock SM8150
 * configuration enables CVP with separate DSP queues. For this single
 * video-only query we use the VPU5 !domain_cvp branch, no DSP client,
 * QDSS or hardware collapse. The cepheus VIDC DT has no qcom,reg-presets.
 */
#ifndef CEPHEUS_VENUS_BOOT_H
#define CEPHEUS_VENUS_BOOT_H

enum {
	/* Page bases 0x0aad0000, 0x0aadc000 and 0x0aae0000. Neither VIDC
	 * codecs nor VideoCC (0x0ab00000) are mapped by this driver. */
	VB_PAGE = 0x4000, VB_CS = 0x0aad0000, VB_IC = 0x0aadc000, VB_WR = 0x0aae0000,
	VB_SOFT_CLEAR = 0x201c, VB_DSP_Q = 0x2034, VB_DSP_UC = 0x2038, VB_DSP_SIZE = 0x203c,
	VB_INIT = 0x2048, VB_STATUS = 0x204c, VB_INFO = 0x2050, VB_TABLE = 0x2054,
	VB_SFR = 0x205c, VB_MMAP = 0x2060, VB_UC = 0x2064, VB_SIZE = 0x2068,
	VB_SOFT = 0x3018, VB_H2A = 1u << 15,
	VB_VERSION = 0, VB_IRQ = 0x0c, VB_MASK = 0x10, VB_CLEAR = 0x14,
	VB_CLOCK = 0x2000, VB_CGC = 0x2010, VB_CPU = 0x2014,
	VB_A2H = 4, VB_WATCHDOG = 16,
	VB_CMD_READ = 84, VB_CMD_WRITE = 85, VB_MSG_WRITE = 99, VB_DBG_WRITE = 113,
	VB_DATA = VENUS_HFI_TABLE_BYTES / 4, VB_WORDS = VENUS_HFI_RING_BYTES / 4
};
_Static_assert(VENUS_IOVA_FIRST == 0x25800000 && VENUS_HFI_SHARED_BYTES == 0x300000 &&
    VB_DATA == 114 && VB_WORDS == 204800, "Review VPU5 queues");
_Static_assert(VB_WR + VB_PAGE <= 0x0ab00000 && VB_IC + VB_PAGE == VB_WR, "VIDC apertures");

/* Keep this object outside DMA memory and off the kernel stack. */
struct venus_boot {
	vm_offset_t cs, ic, wrapper;
	struct venus_hfi hfi;
	const struct venus_smmu_token *owner;
	uint64_t generation;
	uint32_t saved_clock, saved_cgc, saved_mask, hw, status, irq;
	uint32_t next[3], rx[VENUS_HFI_RX_BYTES / 4];
	uint32_t debug, messages, encoder_mask, error, last_type, ack_bytes;
	bool touched, prepared, started, ready, sent, done;
};

static void
venus_boot_write(vm_offset_t reg, uint32_t value)
{
	wr(reg, value);
	darwin_barrier();
}

static bool
venus_boot_put(vm_offset_t reg, uint32_t value)
{
	venus_boot_write(reg, value);
	uint32_t got = rd(reg);
	if (got == value) return true;
	say("venus-boot: offset=%#x want=%#x got=%#x\n", (unsigned)(reg & (VB_PAGE - 1)), value, got);
	return false;
}

static bool
venus_boot_prepare(struct venus_boot *b, uint8_t *uc, const struct venus_smmu_token *t)
{
	uintptr_t base = (uintptr_t)uc;
	if (!b || !uc || !t || (base & (VB_PAGE - 1)) || base > UINTPTR_MAX - VENUS_HFI_SHARED_BYTES ||
	    (base < (uintptr_t)(b+1) && (uintptr_t)b < base + VENUS_HFI_SHARED_BYTES) ||
	    (base < (uintptr_t)(t+1) && (uintptr_t)t < base + VENUS_HFI_SHARED_BYTES) ||
	    b->owner || PAGE_SIZE != VB_PAGE || leaving || !venus_smmu_confirm(t)) return false;
	/* The caller passes the same wired VA as venus_smmu_attach. */
	memset(b, 0, sizeof(*b));
	b->owner = t;
	b->generation = t->generation;
	b->wrapper = ml_io_map_unmappable(VB_WR, VB_PAGE, VM_WIMG_IO);
	b->cs = ml_io_map_unmappable(VB_CS, VB_PAGE, VM_WIMG_IO);
	b->ic = ml_io_map_unmappable(VB_IC, VB_PAGE, VM_WIMG_IO);
	if (!b->wrapper || !b->cs || !b->ic) return false;

	/* No cached/uncached aliases. The command payload at byte 456
	 * shares a cache line with the DBG indices. Stage it while the
	 * VPU is held in reset and leave CMD.write_idx zero until READY. */
	memset(uc, 0, VENUS_HFI_SHARED_BYTES);
	struct venus_hfi_cmd cmd;
	if (venus_hfi_init(&b->hfi, uc, VENUS_HFI_SHARED_BYTES, VENUS_IOVA_FIRST) ||
	    venus_hfi_sys_init(&cmd) || cmd.word[0] != 12) return false;
	for (unsigned i = 0; i < 3; i++) b->hfi.base[VB_DATA+i] = cmd.word[i];
	b->hfi.base[VENUS_HFI_QUEUE_BYTES / 4] = 4096; /* SFR.bufSize, no QDSS */
	darwin_cache_flush((uintptr_t)uc, (uintptr_t)uc + VENUS_HFI_SHARED_BYTES);

	vm_offset_t w = b->wrapper;
	b->hw = rd(w + VB_VERSION);
	b->saved_mask = rd(w + VB_MASK);
	b->saved_clock = rd(w + VB_CLOCK);
	b->saved_cgc = rd(w + VB_CGC);
	b->irq = rd(w + VB_IRQ);
	say("venus-boot: version=%#x mask=%#x irq=%#x clock=%#x cgc=%#x\n",
	    b->hw, b->saved_mask, b->irq, b->saved_clock, b->saved_cgc);
	if (!b->hw || b->hw == ~0u || b->saved_mask == ~0u ||
	    (b->irq & (VB_A2H | VB_WATCHDOG))) return false;
	/* Poll from the driver thread. XNU has no handler on SPI 174. Do
	 * not expose CPU/watchdog interrupts to the GIC during the test. */
	b->touched = true;
	b->prepared = venus_boot_put(w + VB_CGC, 0) && venus_boot_put(w + VB_CLOCK, 0) &&
	    venus_boot_put(w + VB_MASK, b->saved_mask | VB_A2H | VB_WATCHDOG);
	return b->prepared;
}

static bool
venus_boot_restore(struct venus_boot *b, bool quiesced)
{
	if (!b || !quiesced) return false;
	if (!b->owner) return true;
	if (b->owner->generation != b->generation) {
		say("venus-boot: restore owner changed\n");
		return false;
	}
	b->prepared = false;
	if (b->touched) {
		/* Do not access CPU CS after PAS shutdown. It owns the CPU
		 * reset and the queue scratch registers. Only restore wrapper
		 * state that was changed before PAS. */
		vm_offset_t w = b->wrapper;
		/* A final message IRQ can arrive across the shutdown boundary.
		 * Only acknowledge known wrapper bits, with a bounded readback.
		 * A stuck line still pins the lease and all private memory. */
		uint32_t status = rd(w + VB_IRQ) & (VB_A2H | VB_WATCHDOG);
		if (status) venus_boot_write(w + VB_CLEAR, status);
		unsigned retries = 0;
		while ((status = rd(w + VB_IRQ) & (VB_A2H | VB_WATCHDOG)) && retries < 10) {
			if (status & VB_WATCHDOG) break;
			venus_boot_write(w + VB_CLEAR, VB_A2H);
			sleep_us(50);
			retries++;
		}
		if (status || retries)
			say("venus-boot: restore IRQ pending=%#x retries=%u\n", status, retries);
		if (status || !venus_boot_put(w + VB_CLOCK, b->saved_clock) ||
		    !venus_boot_put(w + VB_CGC, b->saved_cgc) ||
		    !venus_boot_put(w + VB_MASK, b->saved_mask)) return false;
	}
	if (b->hfi.base) {
		uintptr_t va = (uintptr_t)b->hfi.base;
		darwin_cache_invalidate(va, va + VENUS_HFI_SHARED_BYTES);
		b->hfi.base = NULL;
	}
	if (b->ic) ml_io_unmap(b->ic, VB_PAGE);
	if (b->cs) ml_io_unmap(b->cs, VB_PAGE);
	if (b->wrapper) ml_io_unmap(b->wrapper, VB_PAGE);
	b->ic = b->cs = b->wrapper = 0;
	b->touched = false;
	b->owner = NULL;
	return true;
}

static bool
venus_boot_poll(struct venus_boot *b)
{
	if (leaving) return false;
	b->irq = rd(b->wrapper + VB_IRQ);
	b->status = rd(b->cs + VB_STATUS);
	if ((b->status & 0xfe) || (b->irq & VB_WATCHDOG)) return false;
	if (b->irq & VB_A2H) {
		venus_boot_write(b->cs + VB_SOFT_CLEAR, 1);
		venus_boot_write(b->wrapper + VB_CLEAR, VB_A2H);
	}
	return true;
}

/* END_DONE may be visible in the queue before the interrupt reaches
 * the wrapper. Drain its source while PAS still owns a running CPU.
 * Never call this after shutdown; restore only accesses the wrapper. */
static inline bool
venus_boot_finish(struct venus_boot *b, const struct venus_smmu_token *t)
{
	if (!b || !t || !b->started || !b->done || !b->touched || b->owner != t ||
	    b->generation != t->generation || !venus_smmu_confirm(t)) return false;
	for (unsigned i = 0; i < 10; i++) {
		if (!venus_boot_poll(b) || !(b->status & 1)) return false;
		sleep_us(50);
		uint32_t pending = rd(b->wrapper + VB_IRQ) & (VB_A2H | VB_WATCHDOG);
		if (!pending) {
			say("venus-boot: final irq=%#x checks=%u\n", b->irq, i+1);
			return true;
		}
		if (pending & VB_WATCHDOG) return false;
	}
	return false;
}

static void
venus_boot_text(const char *source, const volatile uint8_t *bytes, uint32_t length)
{
	char text[97];
	unsigned n = 0;
	while (n < length && n < sizeof(text) - 1) {
		uint8_t c = bytes[n];
		if (!c) break;
		text[n++] = c >= 32 && c < 127 ? (char)c : ' ';
	}
	text[n] = 0;
	if (n) say("venus-boot: %s %s\n", source, text);
}

/* This exchange ends with PAS shutdown. Never return the two RX read
 * indices to the producer. This prevents a host clean from clobbering
 * adjacent VPU-owned write indices on a non-coherent machine. A producer
 * cannot wrap or overwrite these packets because the read indices stay
 * zero. Abort on full rings, malformed sizes or any attempt to rewind.
 * A continuing video session requires coherent or uncached shared memory. */
static bool
venus_boot_receive(struct venus_boot *b, unsigned q)
{
	volatile uint32_t *p = b->hfi.base;
	unsigned index = q == VENUS_HFI_DBG ? VB_DBG_WRITE : VB_MSG_WRITE;
	darwin_cache_invalidate((uintptr_t)p, (uintptr_t)(p + VB_DATA));
	uint32_t end = p[index], at = b->next[q];
	if (p[index-1] || end >= VB_WORDS || end < at) return false;
	if (at == end) return true;
	volatile uint32_t *data = p + VB_DATA + q * VB_WORDS;
	/* Copy only complete, bounded packets announced by write_idx.
	 * Limit each poll to avoid starvation by continuous debug output. */
	for (unsigned batch = 0; at < end && batch < 16; batch++) {
		uint32_t avail = end - at;
		if (avail > VENUS_HFI_RX_BYTES / 4) avail = VENUS_HFI_RX_BYTES / 4;
		darwin_cache_invalidate((uintptr_t)(data + at), (uintptr_t)(data + at + avail));
		uint32_t bytes = data[at];
		if (bytes < 8 || (bytes & 3) || bytes / 4 > avail) return false;
		b->rx[0] = bytes;
		for (unsigned i = 1; i < bytes / 4; i++) b->rx[i] = data[at+i];
		struct venus_hfi_reply reply;
		b->last_type = b->rx[1];
		if (venus_hfi_decode(&reply, b->rx, bytes)) return false;
		at += bytes / 4;
		b->next[q] = at;
		if (q == VENUS_HFI_DBG) {
			if (reply.type != VENUS_HFI_SYS_DEBUG) return false;
			if (++b->debug <= 4)
				venus_boot_text("DBG", (uint8_t *)b->rx + reply.offset, reply.filled);
			continue;
		}
		b->messages++;
		if (reply.type == VENUS_HFI_SYS_IDLE) continue;
		if (reply.type == VENUS_HFI_EVENT)
			say("venus-boot: event=%#x data=%#x/%#x\n", reply.event, reply.data1, reply.data2);
		if (reply.type != VENUS_HFI_SYS_INIT_DONE || !b->sent || b->ack_bytes) return false;
		b->error = reply.error;
		b->encoder_mask = reply.encoder_mask;
		if (reply.error || p[VB_CMD_READ] != 3 || p[VB_CMD_WRITE] != 3) return false;
		b->ack_bytes = bytes;
	}
	return true;
}

static bool
venus_boot_start(struct venus_boot *b, const struct venus_smmu_token *t)
{
	if (!b || !b->prepared || b->started || !t || b->owner != t ||
	    t->generation != b->generation || leaving || !venus_smmu_confirm(t)) return false;
	b->started = true;
	vm_offset_t c = b->cs;
	const uint32_t addr = VENUS_IOVA_FIRST;
	const uint32_t size = VENUS_HFI_SHARED_BYTES;
	volatile uint32_t *p = b->hfi.base;
	if (!venus_boot_poll(b) || (b->status & 1) ||
	    (rd(b->wrapper + VB_MASK) & (VB_A2H | VB_WATCHDOG)) != (VB_A2H | VB_WATCHDOG) ||
	    !venus_boot_put(c + VB_UC, addr) || !venus_boot_put(c + VB_SIZE, size) ||
	    !venus_boot_put(c + VB_TABLE, addr) || !venus_boot_put(c + VB_INFO, 1) ||
	    !venus_boot_put(c + VB_SFR, addr + VENUS_HFI_QUEUE_BYTES) ||
	    !venus_boot_put(c + VB_MMAP, 0) ||
	    !venus_boot_put(c + VB_DSP_Q, addr) || !venus_boot_put(c + VB_DSP_UC, addr) ||
	    !venus_boot_put(c + VB_DSP_SIZE, size)) goto fail;

	say("venus-boot: uc=%#x bytes=%u poll=1 cvp=0 ctrl_init=1\n", addr, size);
	uint64_t begin = now_us();
	venus_boot_write(c + VB_INIT, 1);
	/* MiCode samples CTRL_STATUS 1000 times, 50 to 100 us apart. */
	for (unsigned i = 0; i < 1000 && now_us() - begin < 100000; i++) {
		if (!venus_boot_poll(b)) goto fail;
		if (b->status & 1) {
			b->ready = true;
			break;
		}
		sleep_us(50);
	}
	if (!b->ready || !venus_smmu_confirm(t)) goto fail;
	darwin_cache_invalidate((uintptr_t)p, (uintptr_t)(p + VB_DATA));
	if (p[VB_CMD_READ] || p[VB_CMD_WRITE] || p[VB_MSG_WRITE]) goto fail;
	/* Publish just the write index. CMD.read_idx remains zero until
	 * publication. Always notify for this initial empty-to-ready edge. */
	p[VB_CMD_WRITE] = 3;
	darwin_cache_flush((uintptr_t)(p + VB_CMD_WRITE), (uintptr_t)(p + VB_CMD_WRITE + 1));
	b->sent = true;
	venus_boot_write(b->ic + VB_SOFT, VB_H2A);
	say("venus-boot: cpu_ready=%#x SYS_INIT sent=1\n", b->status);
	begin = now_us();
	/* msm_vidc_platform.c, sm8150_common_data hw-resp-timeout = 1000 ms. */
	for (unsigned i = 0; i < 10000 && now_us() - begin < 1000000; i++) {
		if (!venus_boot_poll(b) || !(b->status & 1) ||
		    !venus_boot_receive(b, VENUS_HFI_DBG) ||
		    !venus_boot_receive(b, VENUS_HFI_MSG)) goto fail;
		if (b->ack_bytes) {
			if (!venus_smmu_confirm(t)) goto fail;
			b->done = true;
			say("venus-boot: SYS_INIT_DONE bytes=%u encoders=%#x avc=%u\n", b->ack_bytes,
			    b->encoder_mask, (unsigned)!!(b->encoder_mask & VENUS_HFI_H264));
			return !!(b->encoder_mask & VENUS_HFI_H264);
		}
		if ((i & 255) == 255 && !venus_smmu_confirm(t)) goto fail;
		sleep_us(100);
	}
fail:
	darwin_cache_invalidate((uintptr_t)p, (uintptr_t)(p + VB_DATA));
	volatile uint32_t *sfr = p + VENUS_HFI_QUEUE_BYTES / 4;
	darwin_cache_invalidate((uintptr_t)sfr, (uintptr_t)sfr + 4096);
	if (*sfr == 4096) venus_boot_text("SFR", (volatile uint8_t *)(sfr + 1), 4092);
	say("venus-boot: failed ready=%u sent=%u ctrl=%#x irq=%#x cpu=%#x cmd=%u/%u msg=%u dbg=%u type=%#x error=%#x\n",
	    (unsigned)b->ready, (unsigned)b->sent, b->status, b->irq, rd(b->wrapper + VB_CPU),
	    p[VB_CMD_READ], p[VB_CMD_WRITE], p[VB_MSG_WRITE], p[VB_DBG_WRITE], b->last_type, b->error);
	return false;
}
#endif
