/* SPDX-License-Identifier: APSL-2.0
 * SM8150 GPUCC after CX acknowledgement. Only the caller can establish the
 * lifetime of its own CX request and of the mapped GPUCC register page.
 */
#ifndef CEPHEUS_A640_GMU_CLOCK_STATE_H
#define CEPHEUS_A640_GMU_CLOCK_STATE_H

enum a640_clock_word {
	A640_GMU_CX_BRANCH, A640_GMU_GX_BRANCH, A640_GMU_XO_BRANCH,
	A640_GMU_ROOT_CMD, A640_GMU_ROOT_CFG, A640_GMU_CLOCK_WORDS
};

struct a640_clock_state {
	uint32_t word[A640_GMU_CLOCK_WORDS];
};

enum a640_clock_sample_result {
	A640_CLOCK_STABLE, A640_CLOCK_ACCESS_LOST, A640_CLOCK_CHANGING
};

/* Offsets relative to GPUCC at 0x02c90000. The caller rechecks its held
 * CX and the accessibility of CFG_AHB before each read and after sampling.
 * No rate/oscillator measurement or clock ownership follows from a sample. */
static inline enum a640_clock_sample_result
a640_gmu_clock_sample(void *context, bool (*held)(void *),
    uint32_t (*read_gpucc)(void *, unsigned), struct a640_clock_state *out)
{
	static const unsigned offset[A640_GMU_CLOCK_WORDS] = {
		0x1098, 0x1064, 0x109c, 0x1120, 0x1124
	};
	struct a640_clock_state first;
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < A640_GMU_CLOCK_WORDS; i++) {
			if (!held(context))
				return A640_CLOCK_ACCESS_LOST;
			uint32_t value = read_gpucc(context, offset[i]);
			if (value == ~(uint32_t)0)
				return A640_CLOCK_ACCESS_LOST;
			if (!pass)
				first.word[i] = value;
			else if (first.word[i] != value)
				return A640_CLOCK_CHANGING;
		}
	}
	if (!held(context))
		return A640_CLOCK_ACCESS_LOST;
	if (first.word[A640_GMU_ROOT_CMD] & 1u)
		return A640_CLOCK_CHANGING;
	*out = first;
	return A640_CLOCK_STABLE;
}

/* Enable request and BRANCH_HALT hardware status are independent fields. */
enum a640_branch_state {
	A640_BRANCH_HALTED, A640_BRANCH_RUNNING, A640_BRANCH_ENABLED_HALTED,
	A640_BRANCH_RUNNING_UNREQUESTED
};

static inline enum a640_branch_state
a640_gmu_branch_state(uint32_t cbcr)
{
	bool enabled = (cbcr & 1u) != 0;
	bool running = !(cbcr >> 31) || ((cbcr >> 28) & 7u) == 2u;
	if (running)
		return enabled ? A640_BRANCH_RUNNING : A640_BRANCH_RUNNING_UNREQUESTED;
	return enabled ? A640_BRANCH_ENABLED_HALTED : A640_BRANCH_HALTED;
}
#endif
