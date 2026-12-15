/* A single SpringBoard reader follows the read-only hardware edge history. */
#ifndef HAKIOS_BUTTON_ACTION_READER_H
#define HAKIOS_BUTTON_ACTION_READER_H
#include <stdbool.h>
#include "board/input.h"

struct button_action_reader {
	uint64_t cursor;
	uint32_t held;
	bool started;
};

typedef void (*button_action_handler)(uint32_t key, bool down);

static void
button_action_reset(struct button_action_reader *reader, button_action_handler handle)
{
	for (uint32_t key = HAKIOS_BUTTON_VOLUME_UP; key <= HAKIOS_BUTTON_VOLUME_DOWN; key++) {
		if (reader->held & (1u << key)) {
			handle(key, false);
		}
	}
	reader->held = 0;
	reader->started = false;
}

/* False signals a gap. An old press can no longer be paired with its release.
 * Cancel held volume buttons and resume after the current snapshot. */
static bool
button_action_consume(struct button_action_reader *reader, const struct hakios_button_actions *snap,
    button_action_handler handle)
{
	uint64_t pending = snap->latest_seq - reader->cursor;
	bool complete = true;

	if (reader->started) {
		complete = snap->latest_seq >= reader->cursor && pending <= HAKIOS_BUTTON_ACTION_COUNT;
		for (uint64_t n = 0; complete && n < pending; n++) {
			uint64_t seq = reader->cursor + n + 1;
			complete = snap->events[(seq - 1) % HAKIOS_BUTTON_ACTION_COUNT].seq == seq;
		}
		if (!complete) {
			button_action_reset(reader, handle);
		}
	}
	if (reader->started) {
		for (uint64_t n = 0; n < pending; n++) {
			const struct hakios_button_action *action = &snap->events[(reader->cursor + n) % HAKIOS_BUTTON_ACTION_COUNT];
			uint32_t key = action->key;
			if ((key != HAKIOS_BUTTON_VOLUME_UP && key != HAKIOS_BUTTON_VOLUME_DOWN && key != HAKIOS_BUTTON_RINGER) ||
			    (action->type != HAKIOS_BUTTON_DOWN && action->type != HAKIOS_BUTTON_UP)) {
				continue;
			}
			bool down = action->type == HAKIOS_BUTTON_DOWN;
			uint32_t bit = 1u << key;
			if (!!(reader->held & bit) == down) {
				continue;
			}
			reader->held ^= bit;
			if (key != HAKIOS_BUTTON_RINGER || down) {
				handle(key, down);
			}
		}
	}
	reader->started = true;
	reader->cursor = snap->latest_seq;
	return complete;
}
#endif
