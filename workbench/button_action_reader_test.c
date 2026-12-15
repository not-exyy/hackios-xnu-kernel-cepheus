/* SpringBoard follows the kernel's physical input history without replaying old presses. */
#include <assert.h>
#include <stdio.h>
#include "../userland/userland/src/button_action_reader.h"

static unsigned seen[64], count;

static void record(uint32_t key, bool down)
{
	assert(count < sizeof(seen) / sizeof(seen[0]));
	seen[count++] = key * 2 + down;
}

static void edge(struct hakios_button_actions *s, uint32_t key, uint32_t type)
{
	uint64_t seq = ++s->latest_seq;
	s->events[(seq - 1) % HAKIOS_BUTTON_ACTION_COUNT] = (struct hakios_button_action){ .seq=seq, .key=key, .type=type };
}

int main(void)
{
	struct button_action_reader cursor = { 0 };
	struct hakios_button_actions s = { 0 };
	const unsigned up = HAKIOS_BUTTON_VOLUME_UP, down = HAKIOS_BUTTON_VOLUME_DOWN, ai = HAKIOS_BUTTON_RINGER;

	edge(&s, up, HAKIOS_BUTTON_DOWN);
	assert(button_action_consume(&cursor, &s, record) && count == 0);
	edge(&s, up, HAKIOS_BUTTON_UP);
	edge(&s, ai, HAKIOS_BUTTON_DOWN);
	edge(&s, ai, HAKIOS_BUTTON_DOWN);
	edge(&s, ai, HAKIOS_BUTTON_UP);
	edge(&s, ai, HAKIOS_BUTTON_DOWN);
	edge(&s, down, HAKIOS_BUTTON_DOWN);
	edge(&s, down, HAKIOS_BUTTON_UP);
	edge(&s, up, HAKIOS_BUTTON_DOWN);
	assert(button_action_consume(&cursor, &s, record) && count == 5);
	assert(seen[0] == ai*2+1 && seen[1] == ai*2+1 && seen[2] == down*2+1 && seen[3] == down*2 && seen[4] == up*2+1);
	assert(button_action_consume(&cursor, &s, record) && count == 5);

	for (unsigned i=0; i <= HAKIOS_BUTTON_ACTION_COUNT; i++) {
		edge(&s, ai, HAKIOS_BUTTON_DOWN);
	}
	assert(!button_action_consume(&cursor, &s, record) && count == 6 && seen[5] == up*2);
	edge(&s, down, HAKIOS_BUTTON_DOWN);
	edge(&s, down, HAKIOS_BUTTON_UP);
	s.events[(s.latest_seq-1) % HAKIOS_BUTTON_ACTION_COUNT].seq = 0;
	assert(!button_action_consume(&cursor, &s, record) && count == 6);
	edge(&s, down, HAKIOS_BUTTON_DOWN);
	assert(button_action_consume(&cursor, &s, record) && count == 7 && seen[6] == down*2+1);
	s.latest_seq = 0;
	assert(!button_action_consume(&cursor, &s, record) && count == 8 && seen[7] == down*2);

	cursor.started = false;
	s.latest_seq = UINT64_MAX-1;
	assert(button_action_consume(&cursor, &s, record) && count == 8);
	edge(&s, ai, HAKIOS_BUTTON_DOWN);
	assert(button_action_consume(&cursor, &s, record) && count == 9 && seen[8] == ai*2+1);
	puts("button_action_reader: ok");
	return 0;
}
