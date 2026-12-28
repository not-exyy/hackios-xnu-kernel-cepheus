/* SM8150 non-reordering AVC path. One queued input per compressed picture.
 * No frame dropping, timestamp synthesis, reordering or subframe assembly. */
#include "venus-output.h"

int
venus_output_init(struct venus_output *out, struct venus_session *s)
{
	if (!out || !s || s->state != VENUS_RUNNING || s->next_tag != 1)
		return VENUS_HFI_INVALID;
	__builtin_memset(out, 0, sizeof(*out));
	out->session = s;
	return VENUS_HFI_OK;
}

int
venus_output_queue(struct venus_output *out, uint32_t index, uint64_t pts_us,
    uint32_t eos, uint32_t *kick)
{
	if (!kick)
		return VENUS_HFI_INVALID;
	*kick = 0;
	if (!out || !out->session || out->failed)
		return VENUS_HFI_INVALID;
	struct venus_session *s = out->session;
	int picture = index < s->config.inputs && !eos;
	if ((out->held.type && index == out->held_slot) ||
	    (picture && out->count == VENUS_SESSION_SLOTS))
		return VENUS_HFI_AGAIN;
	uint32_t tag = s->next_tag;
	int rc = venus_session_queue(s, index, pts_us, eos, kick);
	if (!rc && picture) {
		uint32_t tail = (out->head + out->count) % VENUS_SESSION_SLOTS;
		out->fifo[tail] = (struct venus_ticket){ pts_us, tag };
		out->count++;
	}
	return rc;
}

int
venus_output_step(struct venus_output *out, uint32_t *rx, uint32_t capacity,
    struct venus_hfi_reply *reply, uint32_t *kick)
{
	if (!kick)
		return VENUS_HFI_INVALID;
	*kick = 0;
	if (!out || !out->session || out->failed || out->held.type)
		return VENUS_HFI_INVALID;
	struct venus_session *s = out->session;
	int rc = venus_session_step(s, rx, capacity, reply, kick);
	if (rc || reply->type != VENUS_HFI_FILL_DONE)
		return rc;

	/* The session matched the submitted FTB, including its tag and length.
	 * Resolve only an owned output mapping. Never expose flush discards. */
	if (s->state == VENUS_FLUSH)
		return VENUS_HFI_OK;
	for (uint32_t i = s->config.inputs; i < s->config.inputs + s->config.outputs; i++) {
		if (s->slot[i].iova == reply->iova) {
			out->held_slot = i;
			out->held = *reply;
			return VENUS_HFI_OK;
		}
	}
	out->failed = 1;
	return VENUS_HFI_CORRUPT;
}

static int
output_error(struct venus_output *out, int rc)
{
	out->failed = 1;
	return rc;
}

int
venus_output_take(struct venus_output *out, uint64_t iova,
    const void *base, size_t mapped_bytes, uint8_t *dst, size_t capacity,
    struct venus_output_sample *sample)
{
	if (!sample)
		return VENUS_AVCC_INVALID;
	*sample = (struct venus_output_sample){ 0 };
	if (!out || !out->session || out->failed || out->held.type != VENUS_HFI_FILL_DONE)
		return VENUS_AVCC_INVALID;
	const struct venus_hfi_reply *r = &out->held;
	const struct venus_slot *slot = &out->session->slot[out->held_slot];
	if (!base || iova != r->iova || slot->iova != iova || slot->pending.word[0] ||
	    slot->bytes != r->allocated || mapped_bytes < slot->bytes ||
	    r->offset > r->allocated || r->filled > r->allocated - r->offset ||
	    (!r->filled && (r->flags & VENUS_HFI_CODEC_CONFIG)))
		return output_error(out, VENUS_AVCC_INVALID);

	uint32_t eos = !!(r->flags & VENUS_HFI_EOS);
	int picture = r->filled && !(r->flags & VENUS_HFI_CODEC_CONFIG);
	if (picture) {
		const struct venus_ticket *ticket = &out->fifo[out->head];
		if (!out->count || ticket->pts_us != r->timestamp_us ||
		    ticket->input_tag != r->input_tag)
			return output_error(out, VENUS_AVCC_INVALID);
	}
	if (eos && out->count != (uint32_t)picture)
		return output_error(out, VENUS_AVCC_INVALID);

	int rc = VENUS_OUTPUT_EMPTY;
	if (r->filled) {
		const uint8_t *src = (const uint8_t *)base + r->offset;
		rc = venus_avcc_convert(&out->track, src, r->filled, r->flags,
		    dst, capacity, &sample->avcc);
		if (rc == VENUS_AVCC_SPACE)
			return rc;
		if (rc < 0)
			return output_error(out, rc);
	}
	if (rc == VENUS_AVCC_FRAME) {
		sample->pts_us = r->timestamp_us;
		sample->number = ++out->frames;
		out->head = (out->head + 1) % VENUS_SESSION_SLOTS;
		out->count--;
	}
	sample->eos = eos;
	out->held.type = 0;
	return rc;
}
