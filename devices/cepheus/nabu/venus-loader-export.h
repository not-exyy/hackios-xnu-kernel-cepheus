/* RX2 on the watching core. The first PIL-enabled kernel publishes one
 * immutable capture. Pin the descriptor's location before starting XNU. */
static uint64_t venus_recording_pa;

static void
venus_recording_bind(const struct kernel_live *live, uint64_t slide, uint64_t lo, uint64_t hi)
{
	uint64_t at = (uintptr_t)live;
	venus_recording_pa = 0;
	if (!live || win_size <= PANIC_LOG_RESERVE || win_size > UINT64_MAX - win_base ||
	    lo < win_base || hi > win_base + win_size - PANIC_LOG_RESERVE ||
	    at < lo || at > hi || (at & 7) || sizeof(*live) > hi - at ||
	    live->magic != KERNEL_LIVE_MAGIC || live->magic2 != KERNEL_LIVE_MAGIC2 ||
	    live->magic3 != KERNEL_LIVE_MAGIC3 || live->magic4 != KERNEL_LIVE_MAGIC4 ||
	    !live->recording) return;
	/* XNU static addresses are translated modulo 2^64, as in run.c. */
	uint64_t pa = live->recording + slide;
	if (!(pa & 7) && pa >= lo && pa <= hi && hi - pa >= 16)
		venus_recording_pa = pa;
}

static bool
venus_recording_stage(void)
{
	const volatile struct kernel_live *live = running_live;
	uint64_t desc = venus_recording_pa;
	staged_data = NULL;
	staged_len = 0;
	if (!desc || !live || live->stop || live->recording + running_slide != desc) return false;
	const volatile uint64_t *record = (const volatile uint64_t *)(uintptr_t)desc;
	flush_dcache(desc, desc + 16);
	/* XNU cleans the payload and publishes its PA last. */
	uint64_t pa = __atomic_load_n(record, __ATOMIC_ACQUIRE);
	uint64_t n = record[1], ram = win_size - PANIC_LOG_RESERVE;
	if (!pa || (pa & 7) || n < 32 || n > (48ULL << 20) ||
	    pa < win_base || n > ram || pa - win_base > ram - n) return false;
	flush_dcache(pa, pa + n);
	const volatile uint64_t *h = (const volatile uint64_t *)(uintptr_t)pa;
	if (h[0] != 0x3130435641534e56ULL /* VNSAVC01 */ ||
	    h[1] != (1280ULL | (720ULL << 32)) || (h[2] >> 32) < 1 || (h[2] >> 32) > 3 || h[3] != n)
		return false;
	flush_dcache(desc, desc + 16);
	if (live->stop || record[0] != pa || record[1] != n) return false;
	staged_data = (const char *)(uintptr_t)pa;
	staged_len = n;
	return true;
}
