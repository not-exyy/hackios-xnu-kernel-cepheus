/* Only in the disposable interactive input.c. The preceding replay_pair()
 * and its private filter use the same event table as the DCVS=7 trace. */
extern bool darwin_thermal_gx_sample(int32_t *tenths);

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

static void
replay_thread(void *arg, __unused wait_result_t result)
{
	const uint64_t opened = *(const uint64_t *)arg;
	const uint64_t finish = replay_us(opened) + 170000000;
	uint64_t delay, next;
	nanoseconds_to_absolutetime(5000000000ULL, &delay);
	next = opened + delay;
	darwin_tl("nabu-replay: armed trace=TRACE_SHA\n");
	for (unsigned cycle = 1; cycle <= 4; ++cycle) {
		uint64_t cool_since = 0, last = 0;
		while (replay_until(next)) {
			int32_t hot = -1;
			const uint64_t sample = replay_us(mach_absolute_time());
			const bool valid = darwin_thermal_gx_sample(&hot);
			const uint64_t now = replay_us(mach_absolute_time());
			if (darwin_loader_stop_requested())
				goto done;
			/* Reserve two seconds for the entire 1.8 s trace. */
			if (now + 2000000 >= finish) {
				darwin_tl("nabu-replay: timeout cycle=%u\n", cycle);
				goto done;
			}
			if (!valid || hot < 0 || hot > 535 || now - sample > 100000) {
				cool_since = 0;
			} else {
				if (!cool_since || now - last > 250000)
					cool_since = now;
				if (sample >= cool_since + 1500000) {
					darwin_tl("nabu-replay: begin cycle=%u at=%llu sample=%llu hot=%u cool_since=%llu\n",
					    cycle, now, sample, (unsigned)hot, cool_since);
					if (!replay_pair(cycle) || cycle == 4)
						goto done;
					clock_interval_to_deadline(3000, NSEC_PER_MSEC, &next);
					if (replay_us(next) + 1500000 + 2000000 >= finish) {
						darwin_tl("nabu-replay: timeout cycle=%u\n", cycle + 1);
						goto done;
					}
					break;
				}
			}
			last = now;
			clock_interval_to_deadline(100, NSEC_PER_MSEC, &next);
		}
		if (darwin_loader_stop_requested())
			break;
	}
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
