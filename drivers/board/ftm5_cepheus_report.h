/* Xiaomi cepheus fts_521 FIFO, from ftsSoftware.h and the pointer handlers in fts.c. */
#ifndef HAKIOS_FTM5_CEPHEUS_REPORT_H
#define HAKIOS_FTM5_CEPHEUS_REPORT_H

#include <stdbool.h>
#include <stdint.h>

enum { FTM5_REPORT_BYTES = 8, FTM5_CONTACTS = 10 };
enum { FTM5_TOUCH_DOWN = 1, FTM5_TOUCH_MOVE = 2, FTM5_TOUCH_UP = 3 };

struct ftm5_cepheus_slots {
	uint16_t active;
	uint16_t x[FTM5_CONTACTS], y[FTM5_CONTACTS];
	bool gesture_data_pending;
};

struct ftm5_cepheus_point {
	uint8_t type, id;
	uint16_t x, y;
};

/* Xiaomi fts_event_handler skips the record following 53 02 18, even across
 * FIFO reads. Its area/overlap data can look like any event, including 00/03. */
static inline bool
ftm5_cepheus_gesture_record(struct ftm5_cepheus_slots *slots, const uint8_t packet[FTM5_REPORT_BYTES])
{
	if (slots->gesture_data_pending) {
		slots->gesture_data_pending = false;
		return true;
	}
	slots->gesture_data_pending = packet[0] == 0x53 && packet[1] == 0x02 && packet[2] == 0x18;
	return slots->gesture_data_pending;
}

/* The Linux driver caps at the panel edges and advertises 0..1079 and 0..2339. */
static inline uint16_t
ftm5_cepheus_position(unsigned value, unsigned maximum)
{
	if (value >= maximum) {
		return UINT16_MAX;
	}
	return (uint16_t)((uint32_t)value * UINT16_MAX / maximum);
}

/* Start with zeroed slots. A leave carries the last contact position from its slot. */
static inline bool
ftm5_cepheus_decode(struct ftm5_cepheus_slots *slots, const uint8_t *packet,
    unsigned length, struct ftm5_cepheus_point *point)
{
	if (length != FTM5_REPORT_BYTES || !packet || !slots || !point) {
		return false;
	}
	unsigned event = packet[0] >> 4;
	unsigned id = packet[1] >> 4;
	unsigned kind = packet[1] & 15;
	if (event < 1 || event > 3 || id >= FTM5_CONTACTS) {
		return false;
	}

	/* Xiaomi reports finger (1), glove (2), and palm (4) as direct finger contacts.
	 * Hover (5) carries no surface contact and can end a previously touching slot. */
	bool hover = kind == 5;
	if (kind != 1 && kind != 2 && kind != 4 && !hover) {
		return false;
	}

	uint16_t bit = (uint16_t)(1u << id);
	bool active = (slots->active & bit) != 0;
	uint8_t type;
	if (event == 3 || hover) {
		if (!active) {
			return false;
		}
		type = FTM5_TOUCH_UP;
		slots->active &= (uint16_t)~bit;
	} else {
		/* Linux uses the same slot update for enter and motion. */
		type = active ? FTM5_TOUCH_MOVE : FTM5_TOUCH_DOWN;
		unsigned x = packet[2] | ((packet[3] & 15u) << 8);
		unsigned y = ((unsigned)packet[4] << 4) | (packet[3] >> 4);
		slots->x[id] = ftm5_cepheus_position(x, 1079);
		slots->y[id] = ftm5_cepheus_position(y, 2339);
		slots->active |= bit;
	}
	*point = (struct ftm5_cepheus_point){ type, (uint8_t)id, slots->x[id], slots->y[id] };
	return true;
}

#endif /* HAKIOS_FTM5_CEPHEUS_REPORT_H */
