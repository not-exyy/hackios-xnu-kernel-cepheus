/* Inserted only by build-pair-replay.py into a disposable input.c.
 * One writer with private contact slots. No path to touch_post, userland
 * input, CPU frequency hints, or direct GMU/BCM votes. */
uint64_t darwin_replay_last;
FILTER_COPY

static uint64_t
replay_us(uint64_t ticks)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000;
}

static void
replay_wait(uint64_t deadline)
{
	while (mach_absolute_time() < deadline) {
		assert_wait_deadline((event_t)&darwin_replay_last, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
replay_pair(void)
{
	static const struct {
		uint32_t us;
		uint16_t x, y;
		uint8_t type, finger;
	} events[] = {
EVENT_ROWS
	};
	enum { count = sizeof(events) / sizeof(events[0]) };
	static struct { uint64_t at, hint; } record[count];
	uint64_t start = mach_absolute_time();
	for (unsigned i = 0; i < count; ++i) {
		uint64_t offset;
		nanoseconds_to_absolutetime((uint64_t)events[i].us * 1000, &offset);
		replay_wait(start + offset);
		struct darwin_touch t = { 0 };
		t.type = events[i].type;
		t.finger = events[i].finger;
		t.x = events[i].x;
		t.y = events[i].y;
		t.time = mach_absolute_time();
		record[i].at = replay_us(t.time);
		if (t.time - start > offset && replay_us(t.time - start - offset) > 20000) {
			__atomic_store_n(&darwin_replay_last, 0, __ATOMIC_RELEASE);
			darwin_tl("nabu-replay: late event=%u\n", i);
			return;
		}
		replay_update(&t);
		record[i].hint = replay_us(__atomic_load_n(&darwin_replay_last, __ATOMIC_ACQUIRE));
	}
	/* Keep logging outside the timing-sensitive section. */
	for (unsigned i = 0; i < count; ++i)
		darwin_tl("nabu-replay: event=%u type=%u at=%llu hint=%llu\n", i,
		    (unsigned)events[i].type, record[i].at, record[i].hint);
	darwin_tl("nabu-replay: end events=%u start=%llu\n", (unsigned)count, replay_us(start));
}

static void
replay_thread(__unused void *arg, __unused wait_result_t result)
{
	darwin_tl("nabu-replay: armed trace=TRACE_SHA\n");
	uint64_t deadline;
	clock_interval_to_deadline(200000, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		uint64_t after = __atomic_load_n(&darwin_bench_fifo_after, __ATOMIC_ACQUIRE);
		uint64_t cue = __atomic_load_n(&darwin_bench_cue, __ATOMIC_ACQUIRE);
		uint64_t ticks = mach_absolute_time(), now = replay_us(ticks), sample = cue >> 12;
		unsigned hot = (unsigned)(cue & 1023);
		if (after && ticks >= after && ((cue >> 10) & 3) == 1 &&
		    hot <= 535 && sample && sample <= now && now - sample <= 500000) {
			darwin_tl("nabu-replay: begin at=%llu sample=%llu hot=%u fifo=%llu\n",
			    now, sample, hot, replay_us(after));
			replay_pair();
			thread_terminate(current_thread());
			return;
		}
		uint64_t next;
		clock_interval_to_deadline(50, NSEC_PER_MSEC, &next);
		replay_wait(next);
	}
	darwin_tl("nabu-replay: timeout\n");
	thread_terminate(current_thread());
}

static void
replay_arm(void)
{
	static unsigned started;
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("a640_replay", &enabled, sizeof(enabled)) || enabled != 1 ||
	    __atomic_exchange_n(&started, 1, __ATOMIC_RELAXED))
		return;
	thread_t thread;
	if (kernel_thread_start(replay_thread, NULL, &thread) == KERN_SUCCESS)
		thread_deallocate(thread);
	else
		darwin_tl("nabu-replay: thread failed\n");
}

