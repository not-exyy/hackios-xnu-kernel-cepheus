#ifdef NDEBUG
#error "Run with assertions enabled"
#endif
#include "venus-cadence.h"
#include <assert.h>
#include <stdio.h>

static struct venus_cadence
uniform_target(unsigned target, uint64_t start, uint64_t duration)
{
	struct venus_cadence c = {.target = target};
	unsigned intervals = target ? target - 1 : 1800;
	for (unsigned i = 0; i <= intervals; i++)
		assert(venus_cadence_add(&c, start + duration * i / intervals));
	return c;
}

static struct venus_cadence
uniform(uint64_t start, uint64_t duration)
{
	return uniform_target(0, start, duration);
}

static void
sensor_profiles(void)
{
	/* Stage 15 ends after 120 pictures and never certifies a minute.
	 * Stage 16 runs for 1830 intervals paced by the sensor. */
	struct venus_cadence c = {0};
	const uint64_t start = 41234567890ull;
	for (unsigned i = 0; i < 120; i++)
		assert(venus_cadence_add(&c, venus_cadence_due(start, i)));
	assert(c.count == 120 && !venus_cadence_ok(&c));
	c = (struct venus_cadence){.target = 1831};
	for (unsigned i = 0; i < 1831; i++) {
		assert(!venus_cadence_ok(&c));
		assert(venus_cadence_add(&c, venus_cadence_due(start, i)));
	}
	assert(c.count == 1831 && c.last_us - c.first_us == 61000000 && venus_cadence_ok(&c));
	for (unsigned i = 0; i < 61; i++) assert(c.per_second[i] == 30);
	c.per_second[60] = 28;
	assert(!venus_cadence_ok(&c));
	c.per_second[60] = 30;
	assert(!venus_cadence_add(&c, venus_cadence_due(start, 1831)) && !venus_cadence_ok(&c));

	/* Unlike stage 14, both average FPS boundaries lie beyond 60 s. */
	const uint64_t scaled = 1830ull * 10000000;
	const uint64_t shortest = (scaled + 300) / 301, longest = scaled / 299;
	c = uniform_target(1831, start, shortest);
	assert(venus_cadence_ok(&c));
	c = uniform_target(1831, start, shortest - 1);
	assert(!venus_cadence_ok(&c));
	c = uniform_target(1831, start, longest);
	assert(venus_cadence_ok(&c));
	c = uniform_target(1831, start, longest + 1);
	assert(!venus_cadence_ok(&c));

	/* A stall beyond the first full minute still affects the verdict. */
	for (unsigned gap = 50000; gap <= 50001; gap++) {
		c = (struct venus_cadence){.target = 1831};
		for (unsigned i = 0; i < 1830; i++)
			assert(venus_cadence_add(&c, venus_cadence_due(start, i)));
		assert(venus_cadence_add(&c, c.last_us + gap));
		assert(c.max_gap_us == gap && venus_cadence_ok(&c) == (gap == 50000));
	}
}

/* Change only the first three seconds, preserving the total and average. */
static bool
distribution(unsigned first, unsigned second, unsigned third)
{
	struct venus_cadence c = {0};
	for (unsigned s = 0; s < 60; s++) {
		unsigned n = s == 0 ? first : s == 1 ? second : s == 2 ? third : 30;
		for (unsigned i = 0; i < n; i++)
			assert(venus_cadence_add(&c, 789123 + s * 1000000 + i * 1000000 / n));
		assert(c.per_second[s] == n);
	}
	assert(venus_cadence_add(&c, 60789123));
	assert(c.count == 1801 && c.max_gap_us < 50000 && c.per_second[59] == 30);
	return venus_cadence_ok(&c);
}

static bool
one_gap(unsigned gap)
{
	struct venus_cadence c = {0};
	for (unsigned i = 0; i <= 1800; i++)
		assert(venus_cadence_add(&c, i == 1 ? gap : venus_cadence_due(0, i)));
	assert(c.max_gap_us == gap);
	return venus_cadence_ok(&c);
}

int main(void)
{
	sensor_profiles();
	struct venus_cadence c = {0};
	assert(!venus_cadence_ok(NULL) && !venus_cadence_add(NULL, 0));
	assert(!venus_cadence_ok(&c));
	uint64_t start = UINT64_MAX - 60000000;
	assert(venus_cadence_due(start, 0) == start);
	assert(venus_cadence_due(start, 1) == start + 33333);
	assert(venus_cadence_due(start, 2) == start + 66666);
	assert(venus_cadence_due(start, 3) == start + 100000);
	assert(venus_cadence_due(start, 1801) == UINT64_MAX);
	for (unsigned i = 0; i < 1801; i++) {
		assert(!venus_cadence_ok(&c));
		assert(venus_cadence_add(&c, venus_cadence_due(start, i)));
	}
	assert(c.first_us == start && c.last_us == UINT64_MAX && c.max_gap_us == 33334);
	assert(c.count == 1801 && venus_cadence_ok(&c));
	for (unsigned i = 0; i < 60; i++) assert(c.per_second[i] == 30);

	c = uniform(0, 60000000);
	assert(venus_cadence_ok(&c));
	assert(!venus_cadence_add(&c, 60033333) && !venus_cadence_ok(&c));
	c = uniform(0, 59999999);
	assert(!venus_cadence_ok(&c));
	uint64_t longest = 1800ull * 10000000 / 299;
	c = uniform(0, longest);
	assert(venus_cadence_ok(&c));
	c = uniform(0, longest + 1);
	assert(!venus_cadence_ok(&c));
	assert(distribution(29, 31, 30));
	assert(!distribution(28, 31, 31));
	assert(!distribution(32, 29, 29));
	assert(one_gap(50000) && !one_gap(50001));

	c = (struct venus_cadence){0};
	assert(venus_cadence_add(&c, 0) && !venus_cadence_add(&c, 0));
	assert(!venus_cadence_add(&c, 1) && c.count == 1);
	c = (struct venus_cadence){0};
	assert(venus_cadence_add(&c, 100) && !venus_cadence_add(&c, 99));
	c = (struct venus_cadence){0};
	assert(venus_cadence_add(&c, 0) && venus_cadence_add(&c, UINT64_MAX));
	assert(c.max_gap_us == UINT64_MAX && !venus_cadence_ok(&c));
	puts("Venus cadence passed (synthetic VCL arrival times).");
	return 0;
}
