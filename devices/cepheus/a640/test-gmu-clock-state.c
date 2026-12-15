#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "gmu-clock-state.h"

struct sample {
	unsigned checks, reads, fail_check, change_read;
	uint32_t word[5];
};

static bool held(void *ctx)
{
	struct sample *s = ctx;
	return ++s->checks != s->fail_check;
}

static uint32_t read_word(void *ctx, unsigned offset)
{
	struct sample *s = ctx;
	static const unsigned expected[] = { 0x1098, 0x1064, 0x109c, 0x1120, 0x1124 };
	unsigned i = s->reads % 5;
	assert(offset == expected[i]);
	uint32_t word = s->word[i];
	return ++s->reads == s->change_read ? word ^ 1u : word;
}

int main(void)
{
	struct a640_clock_state out = {{ 1, 2, 3, 4, 5 }};
	for (unsigned i = 1; i <= 11; i++) {
		struct sample s = { .fail_check = i };
		assert(a640_gmu_clock_sample(&s, held, read_word, &out) == A640_CLOCK_ACCESS_LOST);
		assert(s.reads == i - 1 && out.word[0] == 1);
	}
	for (unsigned i = 6; i <= 10; i++) {
		struct sample s = { .change_read = i };
		assert(a640_gmu_clock_sample(&s, held, read_word, &out) == A640_CLOCK_CHANGING);
		assert(s.reads == i && out.word[0] == 1);
	}
	struct sample fault = { .word = { 0, UINT32_MAX } };
	assert(a640_gmu_clock_sample(&fault, held, read_word, &out) == A640_CLOCK_ACCESS_LOST);
	struct sample updating = { .word = { 0, 0, 0, 1 } };
	assert(a640_gmu_clock_sample(&updating, held, read_word, &out) == A640_CLOCK_CHANGING);
	struct sample s = { .word = { 0x80004220u, 0x80000000u, 1, 0x80000000u, 0 } };
	assert(a640_gmu_clock_sample(&s, held, read_word, &out) == A640_CLOCK_STABLE);
	assert(s.reads == 10 && out.word[0] == s.word[0]);
	assert(a640_gmu_branch_state(out.word[A640_GMU_CX_BRANCH]) == A640_BRANCH_HALTED);
	assert(a640_gmu_branch_state(1) == A640_BRANCH_RUNNING);
	assert(a640_gmu_branch_state(0xa0000001u) == A640_BRANCH_RUNNING);
	assert(a640_gmu_branch_state(0x80000001u) == A640_BRANCH_ENABLED_HALTED);
	assert(a640_gmu_branch_state(0) == A640_BRANCH_RUNNING_UNREQUESTED);
	puts("PASS: stable sampling, access transitions, changing registers and enabled/halt combinations");
}
