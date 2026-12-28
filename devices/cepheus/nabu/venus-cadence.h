/* Zero-initialize once per run. Feed one monotonic clock sample per VCL
 * picture. Submission deadlines and media timestamps are not arrival times. */
#ifndef CEPHEUS_VENUS_CADENCE_H
#define CEPHEUS_VENUS_CADENCE_H

#include <stdbool.h>
#include <stdint.h>

enum {
	VENUS_CADENCE_FPS = 30,
	VENUS_CADENCE_SECONDS = 60,
	VENUS_CADENCE_FRAMES = VENUS_CADENCE_FPS * VENUS_CADENCE_SECONDS + 1
};

struct venus_cadence {
	uint64_t first_us, last_us, max_gap_us;
	unsigned count, target; /* zero selects the standard 60 s profile */
	uint16_t per_second[VENUS_CADENCE_SECONDS + 1];
	bool invalid;
};

/* Index zero is due immediately. Round only after scaling the whole index. */
static inline uint64_t
venus_cadence_due(uint64_t start, unsigned idx)
{
	uint64_t offset = (uint64_t)idx * 1000000 / VENUS_CADENCE_FPS;
	return offset > UINT64_MAX - start ? UINT64_MAX : start + offset;
}

/* Keep measuring through stalls so the final report includes the worst gap.
 * An extra, repeated or out-of-order sample invalidates the run. */
static inline bool
venus_cadence_add(struct venus_cadence *c, uint64_t now)
{
	if (!c || c->invalid) return false;
	if (c->count >= (c->target ? c->target : VENUS_CADENCE_FRAMES) || (c->count && now <= c->last_us)) {
		c->invalid = true;
		return false;
	}
	if (!c->count) c->first_us = now;
	else {
		uint64_t gap = now - c->last_us;
		if (gap > c->max_gap_us) c->max_gap_us = gap;
	}
	c->last_us = now;
	c->count++;
	/* Half-open seconds from the first arrival. The endpoint at 60 s
	 * completes the measurement without adding a frame to second 59. */
	uint64_t second = (now - c->first_us) / 1000000;
	if (second <= VENUS_CADENCE_SECONDS) c->per_second[second]++;
	return true;
}

static inline bool
venus_cadence_ok(const struct venus_cadence *c)
{
	if (!c || c->invalid || c->count != (c->target ? c->target : VENUS_CADENCE_FRAMES) || c->max_gap_us > 50000)
		return false;
	uint64_t elapsed = c->last_us - c->first_us;
	/* 299 <= intervals * 10^7 / elapsed_us <= 301, without rounding FPS. */
	uint64_t scaled = (uint64_t)(c->count - 1) * 10000000;
	if (elapsed < VENUS_CADENCE_SECONDS * 1000000 ||
	    elapsed > scaled / 299 || elapsed * 301 < scaled) return false;
	unsigned seconds = (unsigned)(elapsed / 1000000);
	if (seconds > VENUS_CADENCE_SECONDS + 1) return false;
	for (unsigned i = 0; i < seconds; i++) {
		if (c->per_second[i] < 29 || c->per_second[i] > 31) return false;
	}
	return true;
}

#endif
