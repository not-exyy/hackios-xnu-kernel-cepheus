/* Only in the disposable long replay input.c. The preceding replay_pair()
 * and its private filter use the same event table as the DCVS=7 trace.
 *
 * One block is two RX2 renewal periods (60 s). It holds a series of three
 * plain pairs, one lock/wake step (dark with a pair, or dark during a boost)
 * and one pair started so that its climb or descent brackets the next
 * renewal. Every power and alignment decision is written to the loader log. */
extern bool darwin_thermal_gx_sample(int32_t *tenths);
extern void darwin_backlight_request_power(uint32_t value);
extern volatile uint64_t darwin_native_renew_us;
extern volatile uint64_t darwin_native_renew_done_us;

#define LONG_BLOCKS 8
#define LONG_SERIES 3
#define LONG_LEAD_RISE 1600000
#define LONG_LEAD_FALL 1880000

/* Bound the stop latency even in the long gap between recorded contacts. */
static bool
replay_until(uint64_t deadline)
{
	while (!darwin_loader_stop_requested()) {
		if (mach_absolute_time() >= deadline)
			return true;
		uint64_t next;
		clock_interval_to_deadline(100, NSEC_PER_MSEC, &next);
		replay_wait(next < deadline ? next : deadline);
	}
	return false;
}

static bool
replay_sleep_us(uint64_t us)
{
	uint64_t deadline;
	nanoseconds_to_absolutetime(us * 1000, &deadline);
	return replay_until(deadline);
}

static struct {
	uint64_t cool_since, last, sample;
	int32_t hot;
	bool valid;
} replay_cool = { .hot = -1 };

/* Same gate as the short replay: a valid reading from both TSENS banks at or
 * below 53.5 C, unchanged for 1.5 s, with no gap over 250 ms. */
static bool
replay_cool_update(void)
{
	int32_t hot = -1;
	const uint64_t sample = replay_us(mach_absolute_time());
	const bool valid = darwin_thermal_gx_sample(&hot);
	const uint64_t now = replay_us(mach_absolute_time());
	replay_cool.sample = sample;
	replay_cool.hot = hot;
	replay_cool.valid = valid;
	if (!valid || hot < 0 || hot > 535 || now - sample > 100000) {
		replay_cool.cool_since = 0;
	} else if (!replay_cool.cool_since || now - replay_cool.last > 250000) {
		replay_cool.cool_since = now;
	}
	replay_cool.last = now;
	return replay_cool.cool_since && sample >= replay_cool.cool_since + 1500000;
}

/* Step 100 ms at a time, sampling the thermal gate, until target_us. */
static bool
replay_wait_us(uint64_t target_us)
{
	for (;;) {
		if (darwin_loader_stop_requested())
			return false;
		const uint64_t now = replay_us(mach_absolute_time());
		if (now >= target_us)
			return true;
		replay_cool_update();
		uint64_t step = now + 100000;
		if (step > target_us)
			step = target_us;
		if (!replay_sleep_us(step))
			return false;
	}
}

/* 1: now >= next_us and the gate is open; 0: limit_us reached; -1: stop. */
static int
replay_wait_ready(uint64_t next_us, uint64_t limit_us)
{
	for (;;) {
		if (darwin_loader_stop_requested())
			return -1;
		const uint64_t now = replay_us(mach_absolute_time());
		const bool cool = replay_cool_update();
		if (now >= limit_us)
			return 0;
		if (now >= next_us && cool)
			return 1;
		uint64_t step = now + 100000;
		if (step > limit_us)
			step = limit_us;
		if (!replay_sleep_us(step))
			return -1;
	}
}

/* Wait until the renewal reply timestamp changes from *seen. */
static bool
replay_renew_change(uint64_t *seen, uint64_t *done_out)
{
	for (;;) {
		if (darwin_loader_stop_requested())
			return false;
		const uint64_t done = __atomic_load_n(&darwin_native_renew_done_us, __ATOMIC_ACQUIRE);
		if (done && done != *seen) {
			*seen = done;
			*done_out = done;
			return true;
		}
		if (!replay_wait_us(replay_us(mach_absolute_time()) + 100000))
			return false;
	}
}

static void
replay_begin(unsigned cycle, const char *kind, unsigned block)
{
	const uint64_t now = replay_us(mach_absolute_time());
	darwin_tl("nabu-replay: begin cycle=%u kind=%s block=%u at=%llu sample=%llu hot=%d cool_since=%llu\n",
	    cycle, kind, block, now, replay_cool.sample, replay_cool.hot, replay_cool.cool_since);
}

static void
replay_thread(void *arg, __unused wait_result_t result)
{
	const uint64_t opened = *(const uint64_t *)arg;
	uint64_t seen = __atomic_load_n(&darwin_native_renew_done_us, __ATOMIC_ACQUIRE);
	unsigned cycle = 0, blocks = 0;
	darwin_tl("nabu-replay: armed trace=TRACE_SHA long=1 blocks=%u series=%u\n", LONG_BLOCKS, LONG_SERIES);
	if (!replay_wait_us(replay_us(opened) + 5000000))
		goto done;
	for (unsigned block = 1; block <= LONG_BLOCKS; ++block) {
		uint64_t base = 0;
		if (!replay_renew_change(&seen, &base))
			goto done;
		darwin_tl("nabu-replay: block=%u base=%llu\n", block, base);
		/* 1. Series of plain pairs, 3 s apart, cool-gated. */
		uint64_t next = base + 1500000;
		for (unsigned i = 0; i < LONG_SERIES; ++i) {
			const int ready = replay_wait_ready(next, base + 18500000);
			if (ready < 0)
				goto done;
			if (ready == 0) {
				darwin_tl("nabu-replay: skip block=%u kind=series hot=%d\n", block, replay_cool.hot);
				break;
			}
			++cycle;
			replay_begin(cycle, "series", block);
			if (!replay_pair(cycle, 0, block))
				goto done;
			next = replay_us(mach_absolute_time()) + 3000000;
			if (next > base + 18500000)
				break;
		}
		/* 2. Lock and wake. Even blocks: dark while idle, with a pair replayed
		 * in the dark. Odd blocks: dark at 1.70 s into a pair, at the top row. */
		if (!replay_wait_us(base + 22000000))
			goto done;
		if (block & 1) {
			const int ready = replay_wait_ready(replay_us(mach_absolute_time()), base + 23000000);
			if (ready < 0)
				goto done;
			if (ready == 1) {
				++cycle;
				replay_begin(cycle, "lock", block);
				if (!replay_pair(cycle, 1700000, block))
					goto done;
				if (!replay_wait_us(base + 25000000))
					goto done;
				darwin_backlight_request_power(1);
				darwin_tl("nabu-replay: power=1 at=%llu block=%u\n", replay_us(mach_absolute_time()), block);
			} else {
				darwin_tl("nabu-replay: skip block=%u kind=lock hot=%d\n", block, replay_cool.hot);
			}
		} else {
			darwin_backlight_request_power(0);
			darwin_tl("nabu-replay: power=0 at=%llu block=%u\n", replay_us(mach_absolute_time()), block);
			if (!replay_wait_us(base + 22500000))
				goto done;
			const int ready = replay_wait_ready(replay_us(mach_absolute_time()), base + 24000000);
			if (ready < 0)
				goto done;
			if (ready == 1) {
				++cycle;
				replay_begin(cycle, "off", block);
				if (!replay_pair(cycle, 0, block))
					goto done;
			} else {
				darwin_tl("nabu-replay: skip block=%u kind=off hot=%d\n", block, replay_cool.hot);
			}
			if (!replay_wait_us(base + 26500000))
				goto done;
			darwin_backlight_request_power(1);
			darwin_tl("nabu-replay: power=1 at=%llu block=%u\n", replay_us(mach_absolute_time()), block);
		}
		/* 3. Pair whose climb (even) or descent (odd) brackets the next renewal. */
		const bool fall = (block & 1) != 0;
		const uint64_t lead = fall ? LONG_LEAD_FALL : LONG_LEAD_RISE;
		if (!replay_wait_us(base + 27000000))
			goto done;
		if (replay_cool_update()) {
			const uint64_t expected = base + 30000000;
			darwin_tl("nabu-replay: align block=%u kind=%s lead=%u expected=%llu\n",
			    block, fall ? "fall" : "rise", (unsigned)lead, expected);
			if (!replay_wait_us(expected - lead))
				goto done;
			if (replay_cool_update()) {
				++cycle;
				replay_begin(cycle, fall ? "align_fall" : "align_rise", block);
				if (!replay_pair(cycle, 0, block))
					goto done;
			} else {
				darwin_tl("nabu-replay: skip block=%u kind=align hot=%d\n", block, replay_cool.hot);
			}
		} else {
			darwin_tl("nabu-replay: skip block=%u kind=align hot=%d\n", block, replay_cool.hot);
		}
		/* Consume the renewal the aligned pair targeted (base + 30 s). */
		uint64_t renewed = 0;
		if (!replay_renew_change(&seen, &renewed))
			goto done;
		darwin_tl("nabu-replay: renew block=%u done=%llu\n", block, renewed);
		++blocks;
	}
	darwin_tl("nabu-replay: done blocks=%u pairs=%u at=%llu\n", blocks, cycle, replay_us(mach_absolute_time()));
done:
	__atomic_store_n(&darwin_replay_last, 0, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static void
replay_arm(void)
{
	static unsigned started;
	static uint64_t opened;
	uint32_t enabled = 0, interactive = 0;
	if (!PE_parse_boot_argn("a640_replay", &enabled, sizeof(enabled)) || enabled != 1 ||
	    !PE_parse_boot_argn("a640_interactive", &interactive, sizeof(interactive)) || interactive != 1 ||
	    darwin_loader_stop_requested() || __atomic_exchange_n(&started, 1, __ATOMIC_RELAXED))
		return;
	opened = mach_absolute_time();
	thread_t thread;
	if (kernel_thread_start(replay_thread, &opened, &thread) == KERN_SUCCESS)
		thread_deallocate(thread);
	else
		darwin_tl("nabu-replay: thread failed\n");
}
