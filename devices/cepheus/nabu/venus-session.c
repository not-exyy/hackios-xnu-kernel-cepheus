/*
 * State and command ordering from the MiCode cepheus-q-oss VIDC driver,
 * msm_vidc.c, msm_vidc_common.c and msm_venc.c. See venus-hfi.md.
 * The caller owns the IOMMU mappings, cache policy, timeouts and interrupts.
 */
#include "venus-session.h"

static int
vs_in_pool(uint64_t iova, uint32_t bytes)
{
	return iova >= VENUS_IOVA_FIRST && iova < VENUS_IOVA_END && bytes &&
	    !(iova & 4095) && !(bytes & 4095) && bytes <= VENUS_IOVA_END - iova;
}

static int
vs_overlap(uint64_t a, uint32_t n, uint64_t b, uint32_t m)
{
	return a < b + m && b < a + n;
}

static int
vs_failed(struct venus_session *s, int error)
{
	s->state = VENUS_FAILED;
	return error;
}

int
venus_session_init(struct venus_session *s, const struct venus_hfi *h,
    const struct venus_session_config *config)
{
	struct venus_hfi_cmd check;
	if (!s || !h || !h->base || !config || h->iova != config->queues_iova ||
	    !vs_in_pool(config->queues_iova, VENUS_HFI_SHARED_BYTES) ||
	    config->inputs < 4 || config->inputs > 32 ||
	    config->outputs < 4 || config->outputs > 32 ||
	    config->inputs + config->outputs > VENUS_SESSION_SLOTS ||
	    venus_hfi_avc(&check, config->session, 0, config->bitrate, config->core_mask))
		return VENUS_HFI_INVALID;
	/* h and config may refer to fields of a reusable, quiescent session. */
	struct venus_hfi transport = *h;
	struct venus_session_config saved = *config;
	__builtin_memset(s, 0, sizeof(*s));
	s->hfi = transport;
	s->config = saved;
	s->state = VENUS_SYS;
	s->next_tag = 1;
	return VENUS_HFI_OK;
}

static int
vs_plan_buffers(struct venus_session *s, const struct venus_hfi_reply *reply)
{
	/* msm_vidc.c registers scratch then persist. Recon is statistics
	 * bookkeeping in this ABI. No separate extradata planes were enabled. */
	static const uint32_t order[] = { VENUS_HFI_INPUT, VENUS_HFI_OUTPUT,
	    VENUS_HFI_SCRATCH, VENUS_HFI_SCRATCH_1, VENUS_HFI_SCRATCH_2,
	    VENUS_HFI_PERSIST, VENUS_HFI_PERSIST_1 };
	const uint32_t ports = (1u << VENUS_HFI_INPUT) | (1u << VENUS_HFI_OUTPUT);
	if ((reply->present & ports) != ports)
		return VENUS_HFI_CORRUPT;
	/* MiCode msm_smem.c routes encoder PERSIST to CP_NON_PIXEL even
	 * for a nonsecure session. Its HFI type remains PERSIST. */
	if (s->cp_persist) {
		const struct venus_hfi_requirement *cp = &reply->req[VENUS_HFI_PERSIST];
		if (!(reply->present & (1u << VENUS_HFI_PERSIST)) ||
		    (reply->present & (1u << VENUS_HFI_PERSIST_1)) ||
		    cp->actual != 1 || !cp->bytes || cp->bytes > VENUS_CP_BYTES ||
		    cp->region > VENUS_CP_BYTES || cp->alignment > VENUS_CP_IOVA)
			return VENUS_HFI_UNSUPPORTED;
	}
	uint64_t total = VENUS_HFI_SHARED_BYTES;
	for (uint32_t i = 0; i < sizeof(order)/sizeof(*order); i++) {
		uint32_t type = order[i];
		const struct venus_hfi_requirement *req = &reply->req[type];
		uint32_t n = req->actual, size = req->bytes, align = req->alignment;
		if (type == VENUS_HFI_INPUT)
			n = s->config.inputs;
		else if (type == VENUS_HFI_OUTPUT)
			n = s->config.outputs;
		else if (!size && !n && !req->minimum && !req->min_host)
			continue;

		if (!size || !n || n < req->minimum || n < req->min_host ||
		    n < req->actual || n > VENUS_SESSION_SLOTS - s->count ||
		    (align & (align - 1)) || align > VENUS_IOVA_END - VENUS_IOVA_FIRST ||
		    req->contiguous > 1)
			return VENUS_HFI_UNSUPPORTED;
		if (type == VENUS_HFI_INPUT && size < VENUS_HFI_NV12_BYTES)
			size = VENUS_HFI_NV12_BYTES;
		if (size < req->region)
			size = req->region;
		if (!s->cp_persist || type != VENUS_HFI_PERSIST)
			total += (((uint64_t)size + 4095) & ~4095ull) * n;
		if (total > VENUS_IOVA_END - VENUS_IOVA_FIRST)
			return VENUS_HFI_UNSUPPORTED;
		for (uint32_t j = 0; j < n; j++) {
			struct venus_slot *slot = &s->slot[s->count++];
			slot->type = type;
			slot->minimum_bytes = size;
			slot->alignment = align < 4096 ? 4096 : align;
			slot->contiguous = req->contiguous;
		}
	}
	s->state = VENUS_BIND;
	return VENUS_HFI_OK;
}

int
venus_session_bind(struct venus_session *s, uint32_t index, uint64_t iova, uint32_t bytes)
{
	if (!s || s->state != VENUS_BIND || index >= s->count)
		return VENUS_HFI_INVALID;
	struct venus_slot *slot = &s->slot[index];
	if (s->cp_persist && slot->type == VENUS_HFI_PERSIST) {
		if (iova != VENUS_CP_IOVA || bytes != VENUS_CP_BYTES)
			return VENUS_HFI_INVALID;
	} else if (!vs_in_pool(iova, bytes) ||
	    vs_overlap(iova, bytes, s->config.queues_iova, VENUS_HFI_SHARED_BYTES))
		return VENUS_HFI_INVALID;
	if (slot->iova || bytes < slot->minimum_bytes || (iova & (slot->alignment - 1)))
		return VENUS_HFI_INVALID;
	for (uint32_t i = 0; i < s->count; i++) {
		const struct venus_slot *other = &s->slot[i];
		if (other->iova && vs_overlap(iova, bytes, other->iova, other->bytes))
			return VENUS_HFI_INVALID;
	}
	slot->iova = (uint32_t)iova;
	slot->bytes = bytes;
	if (++s->bound == s->count) {
		s->cursor = s->config.inputs + s->config.outputs;
		s->state = VENUS_OUTPUT_SIZE;
	}
	return VENUS_HFI_OK;
}

static int
vs_send_next(struct venus_session *s, uint32_t *kick)
{
	struct venus_hfi_cmd cmd;
	const struct venus_session_config *c = &s->config;
	uint32_t id = c->session, expected = 0;
	enum venus_session_state next = s->state;
	int rc;
	switch (s->state) {
	case VENUS_SYS:
		rc = venus_hfi_sys_init(&cmd);
		expected = VENUS_HFI_SYS_INIT_DONE;
		break;
	case VENUS_OPEN:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_OPEN);
		expected = VENUS_HFI_OPEN_DONE;
		break;
	case VENUS_SETUP:
		if (s->cursor < VENUS_HFI_AVC_STEPS)
			rc = venus_hfi_avc(&cmd, id, s->cursor, c->bitrate, c->core_mask);
		else if (s->cursor == VENUS_HFI_AVC_STEPS)
			rc = venus_hfi_count(&cmd, id, VENUS_HFI_INPUT, c->inputs, 4);
		else {
			rc = venus_hfi_count(&cmd, id, VENUS_HFI_OUTPUT, c->outputs, 4);
			next = VENUS_REQUIREMENTS;
		}
		break;
	case VENUS_REQUIREMENTS:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_GET_REQUIREMENTS);
		expected = VENUS_HFI_PROPERTY;
		break;
	case VENUS_OUTPUT_SIZE: {
		/* HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM, as in start_streaming. */
		uint32_t size = s->slot[c->inputs].bytes;
		for (uint32_t i = c->inputs + 1; i < s->cursor; i++)
			if (s->slot[i].bytes < size)
				size = s->slot[i].bytes;
		cmd = (struct venus_hfi_cmd){ { 28, 0x11001, id, 1, 0x20100c, VENUS_HFI_OUTPUT, size } };
		next = s->cursor == s->count ? VENUS_LOAD : VENUS_REGISTER;
		rc = 0;
		break;
	}
	case VENUS_REGISTER:
	case VENUS_RELEASE: {
		const struct venus_slot *slot = &s->slot[s->cursor];
		rc = venus_hfi_internal(&cmd, id, slot->type, slot->iova, slot->bytes,
		    s->state == VENUS_RELEASE);
		if (s->state == VENUS_RELEASE)
			expected = VENUS_HFI_RELEASE_DONE;
		else if (s->cursor + 1 == s->count)
			next = VENUS_LOAD;
		break;
	}
	case VENUS_LOAD:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_LOAD);
		expected = VENUS_HFI_LOAD_DONE;
		break;
	case VENUS_START:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_START);
		expected = VENUS_HFI_START_DONE;
		break;
	case VENUS_FLUSH:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_FLUSH);
		expected = VENUS_HFI_FLUSH_DONE;
		break;
	case VENUS_STOP:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_STOP);
		expected = VENUS_HFI_STOP_DONE;
		break;
	case VENUS_UNLOAD:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_UNLOAD);
		expected = VENUS_HFI_UNLOAD_DONE;
		break;
	case VENUS_END:
		rc = venus_hfi_control(&cmd, id, VENUS_HFI_END);
		expected = VENUS_HFI_END_DONE;
		break;
	default:
		return VENUS_HFI_AGAIN;
	}
	if (!rc)
		rc = venus_hfi_send(&s->hfi, &cmd, kick);
	if (rc)
		return rc == VENUS_HFI_AGAIN ? rc : vs_failed(s, rc);
	if (s->state == VENUS_SETUP || s->state == VENUS_REGISTER)
		s->cursor++;
	s->state = next;
	s->expected = expected;
	return VENUS_HFI_OK;
}

int
venus_session_queue(struct venus_session *s, uint32_t index, uint64_t pts_us,
    uint32_t eos, uint32_t *kick)
{
	if (!kick)
		return VENUS_HFI_INVALID;
	*kick = 0;
	if (!s || (s->state != VENUS_RUNNING && s->state != VENUS_DRAINING) ||
	    index >= s->config.inputs + s->config.outputs || eos > 1 || !s->next_tag)
		return VENUS_HFI_INVALID;
	struct venus_slot *slot = &s->slot[index];
	struct venus_hfi_cmd cmd;
	int rc;
	if (slot->pending.word[0])
		return VENUS_HFI_AGAIN;
	if (slot->type == VENUS_HFI_INPUT) {
		if (s->state != VENUS_RUNNING || (eos && pts_us) ||
		    (!eos && s->have_input && pts_us <= s->last_input))
			return VENUS_HFI_INVALID;
		rc = venus_hfi_empty(&cmd, s->config.session, slot->iova, slot->bytes,
		    s->next_tag, pts_us, eos);
	} else {
		if (pts_us || eos)
			return VENUS_HFI_INVALID;
		rc = venus_hfi_fill(&cmd, s->config.session, slot->iova, slot->bytes, s->next_tag);
	}
	if (!rc)
		rc = venus_hfi_send(&s->hfi, &cmd, kick);
	if (rc)
		return rc == VENUS_HFI_AGAIN ? rc : vs_failed(s, rc);
	slot->pending = cmd;
	s->next_tag++;
	if (eos)
		s->state = VENUS_DRAINING;
	else if (slot->type == VENUS_HFI_INPUT) {
		s->last_input = pts_us;
		s->have_input = 1;
	}
	return VENUS_HFI_OK;
}

static int
vs_complete_buffer(struct venus_session *s, const struct venus_hfi_reply *r)
{
	if (s->state != VENUS_RUNNING && s->state != VENUS_DRAINING &&
	    s->state != VENUS_FLUSH && s->state != VENUS_EOS)
		return VENUS_HFI_CORRUPT;
	uint32_t n = s->config.inputs + s->config.outputs, index;
	for (index = 0; index < n; index++)
		if (venus_hfi_matches(r, &s->slot[index].pending))
			break;
	if (index == n || (r->flags & VENUS_HFI_DATA_CORRUPT))
		return VENUS_HFI_CORRUPT;
	if (r->type == VENUS_HFI_FILL_DONE) {
		enum { INVALID_PTS = 0x100, READ_ONLY = 0x200, END_SUBFRAME = 0x400 };
		/* No deferred reference release or subframe assembly in this path. */
		if (r->flags & (READ_ONLY | END_SUBFRAME))
			return VENUS_HFI_UNSUPPORTED;
		if (r->filled && !(r->flags & VENUS_HFI_CODEC_CONFIG)) {
			/* Baseline, no B frames. Preserve the peer's microsecond PTS. */
			if (s->state == VENUS_EOS || (r->flags & INVALID_PTS) || !s->have_input ||
			    r->timestamp_us > s->last_input ||
			    (s->have_output && r->timestamp_us <= s->last_output))
				return VENUS_HFI_CORRUPT;
			s->last_output = r->timestamp_us;
			s->have_output = 1;
		}
		if (r->flags & VENUS_HFI_EOS) {
			if (s->state != VENUS_DRAINING)
				return VENUS_HFI_CORRUPT;
			s->state = VENUS_EOS;
		}
	}
	s->slot[index].pending.word[0] = 0;
	return VENUS_HFI_OK;
}

static int
vs_on_message(struct venus_session *s, const struct venus_hfi_reply *r)
{
	if (r->error || r->type == VENUS_HFI_EVENT)
		return VENUS_HFI_CORRUPT;
	if (r->type == VENUS_HFI_SYS_IDLE)
		return VENUS_HFI_OK;
	if (r->session != (s->state == VENUS_SYS ? 0u : s->config.session))
		return VENUS_HFI_CORRUPT;
	if (r->type == VENUS_HFI_EMPTY_DONE || r->type == VENUS_HFI_FILL_DONE)
		return vs_complete_buffer(s, r);
	if (!s->expected || s->expected != r->type)
		return VENUS_HFI_CORRUPT;

	s->expected = 0;
	switch (s->state) {
	case VENUS_SYS:
		if (!(r->encoder_mask & VENUS_HFI_H264))
			return VENUS_HFI_UNSUPPORTED;
		s->state = VENUS_OPEN;
		break;
	case VENUS_OPEN:
		s->state = VENUS_SETUP;
		break;
	case VENUS_REQUIREMENTS:
		return vs_plan_buffers(s, r);
	case VENUS_LOAD:
		s->state = VENUS_START;
		break;
	case VENUS_START:
		s->state = VENUS_RUNNING;
		break;
	case VENUS_FLUSH:
		for (uint32_t i = 0; i < s->config.inputs + s->config.outputs; i++)
			if (s->slot[i].pending.word[0])
				return VENUS_HFI_CORRUPT;
		s->state = VENUS_STOP;
		break;
	case VENUS_STOP:
		s->state = VENUS_UNLOAD;
		break;
	case VENUS_UNLOAD:
		s->cursor = s->config.inputs + s->config.outputs;
		s->state = s->cursor == s->count ? VENUS_END : VENUS_RELEASE;
		break;
	case VENUS_RELEASE:
		if (r->iova != s->slot[s->cursor].iova)
			return VENUS_HFI_CORRUPT;
		if (++s->cursor == s->count)
			s->state = VENUS_END;
		break;
	case VENUS_END:
		s->state = VENUS_CLOSED;
		break;
	default:
		return VENUS_HFI_CORRUPT;
	}
	return VENUS_HFI_OK;
}

int
venus_session_step(struct venus_session *s, uint32_t *rx, uint32_t capacity,
    struct venus_hfi_reply *reply, uint32_t *kick)
{
	if (!kick)
		return VENUS_HFI_INVALID;
	*kick = 0;
	if (!s || !rx || !reply || !s->state || s->state == VENUS_CLOSED ||
	    s->state == VENUS_FAILED)
		return VENUS_HFI_INVALID;
	reply->type = 0;
	int rc = venus_hfi_receive(&s->hfi, VENUS_HFI_MSG, rx, capacity, kick);
	if (rc == VENUS_HFI_AGAIN)
		return s->expected ? rc : vs_send_next(s, kick);
	if (rc == VENUS_HFI_SPACE)
		return rc;
	if (!rc)
		rc = venus_hfi_decode(reply, rx, rx[0]);
	if (!rc)
		rc = vs_on_message(s, reply);
	return rc ? vs_failed(s, rc) : VENUS_HFI_OK;
}

int
venus_session_close(struct venus_session *s)
{
	if (!s)
		return VENUS_HFI_INVALID;
	if (s->state == VENUS_BIND)
		s->state = VENUS_END; /* No memory was registered yet. */
	else if (s->state == VENUS_RUNNING || s->state == VENUS_EOS)
		s->state = VENUS_FLUSH;
	else
		return VENUS_HFI_INVALID;
	return VENUS_HFI_OK;
}
