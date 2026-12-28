/* One serialized 720p AVC stream. Use after START_DONE, before submitting
 * any buffers. The caller retains the session, mappings, cache maintenance
 * and IRQ handling described in venus-session.h. Store this off-stack. */
#ifndef CEPHEUS_VENUS_OUTPUT_H
#define CEPHEUS_VENUS_OUTPUT_H

#include "venus-session.h"
#include "venus-avcc.h"

struct venus_ticket {
	uint64_t pts_us;
	uint32_t input_tag;
};

struct venus_output {
	struct venus_session *session;
	struct venus_avcc track;
	struct venus_ticket fifo[VENUS_SESSION_SLOTS];
	uint32_t head, count, frames, failed;
	/* If held.type == VENUS_HFI_FILL_DONE, synchronize this output for
	 * CPU access and call take before another step or requeue of its slot. */
	struct venus_hfi_reply held;
	uint32_t held_slot;
};

struct venus_output_sample {
	struct venus_avcc_sample avcc;
	uint64_t pts_us;
	uint32_t number, eos;
};

int venus_output_init(struct venus_output *out, struct venus_session *session);
/* Use these instead of calling session queue/step directly while streaming.
 * They use VENUS_HFI_* status codes. Retain the pending PTS after EMPTY_DONE,
 * which only returns input memory and can precede the compressed picture. */
int venus_output_queue(struct venus_output *out, uint32_t slot, uint64_t pts_us,
    uint32_t eos, uint32_t *kick);
int venus_output_step(struct venus_output *out, uint32_t *rx, uint32_t capacity,
    struct venus_hfi_reply *reply, uint32_t *kick);

enum { VENUS_OUTPUT_EMPTY = 2 }; /* A zero-byte return, including drained EOS. */
/* Supply the stable CPU view and IOVA of the entire held slot, never a
 * pointer derived from a firmware address. Use separate storage for sample,
 * data, destination and state. Returns VENUS_AVCC_* or VENUS_OUTPUT_EMPTY.
 * Only FRAME advances number (1-based). Respect eos also on a final FRAME.
 * For SPACE retain the slot, grow dst to sample.avcc.bytes, then retry take.
 * On other errors stop recording and tear down the session. */
int venus_output_take(struct venus_output *out, uint64_t iova,
    const void *base, size_t mapped_bytes, uint8_t *dst, size_t capacity,
    struct venus_output_sample *sample);

#endif
