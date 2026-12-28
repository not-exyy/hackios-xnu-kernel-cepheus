/* Serialized 720p30 Annex B throughput probe. Store the context outside the
 * kernel stack. The owner steps the session, rings doorbells, sets deadlines
 * and closes the session after EOS. No sleeps, MMIO or heap allocations here. */
#ifndef CEPHEUS_VENUS_BENCHMARK_H
#define CEPHEUS_VENUS_BENCHMARK_H
#ifndef CEPHEUS_VENUS_CADENCE_H
#include "venus-cadence.h"
#endif
#ifndef CEPHEUS_VENUS_POOL_H
#include "venus-pool.h"
#endif

enum { VENUS_BENCHMARK_FRAMES = 120, VENUS_BENCHMARK_FPS = 30, VENUS_BENCHMARK_MAX = 2700 };

struct venus_benchmark {
	struct venus_pool *pool;
	struct venus_session *session;
	uint32_t sent, returned, received, distinct, configs, idr, empty, untagged;
	uint32_t next_input, next_output, prepared, limit;
	bool paced, streaming, finish; /* Streaming ignores limit until the owner requests EOS. */
	bool (*available)(void);
	int (*source)(uint8_t *, uint32_t, uint32_t);
	bool (*store)(const uint8_t *, uint32_t, uint32_t, uint64_t);
	uint32_t outstanding[VENUS_SESSION_SLOTS];
	/* EBD can precede VCL. Keep the tag until that ordered picture
	 * arrives, even if its input slot has already been reused. */
	uint32_t input_tag[VENUS_SESSION_SLOTS];
	uint64_t signature[VENUS_BENCHMARK_MAX];
	uint64_t wait_since_us;
	uint32_t wait_count, wait_expired;
	uint64_t start_us, first_us, last_us, eos_us, max_gap_us, bytes;
	bool draining, eos;
};

static inline uint64_t
venus_benchmark_pts(uint32_t frame)
{
	return ((uint64_t)frame + 1) * 1000000 / VENUS_BENCHMARK_FPS;
}

/* Frame number and a moving coloured tile. Write both padded planes and the
 * guard bytes deterministically, without reading possibly uncached video RAM. */
static inline void
venus_benchmark_pattern(uint8_t *dst, uint32_t frame)
{
	enum { W = VENUS_HFI_STRIDE, H = VENUS_HFI_HEIGHT, UV = VENUS_HFI_UV_OFFSET };
	static const uint8_t digits[] = { 63, 6, 91, 79, 102, 109, 125, 7, 127, 111 };
	static const uint8_t segments[7][4] = {
		{ 4, 0, 40, 8 }, { 40, 4, 8, 40 }, { 40, 48, 8, 40 },
		{ 4, 84, 40, 8 }, { 0, 48, 8, 40 }, { 0, 4, 8, 40 }, { 4, 42, 40, 8 }
	};
	__builtin_memset(dst, 40, W * H);
	__builtin_memset(dst + W * H, 0, UV - W * H);
	__builtin_memset(dst + UV, 128, W * 368);
	__builtin_memset(dst + UV + W * 368, 0, 4096);
	uint32_t x = frame * 18 % (W - 160), y = 160 + frame * 8 % (H - 320);
	for (uint32_t j = 0; j < 160; j++)
		__builtin_memset(dst + (y + j) * W + x, 178, 160);
	for (uint32_t j = 0; j < 80; j++)
		__builtin_memset(dst + UV + (y / 2 + j) * W + x, 54, 160);
	for (unsigned i = 0; i < 3; i++, frame /= 10) {
		uint8_t digit = digits[frame % 10];
		for (unsigned j = 0; j < 7; j++) {
			if (!(digit & (1u << j))) continue;
			const uint8_t *r = segments[j];
			uint8_t *p = dst + (24 + r[1]) * W + 24 + (2 - i) * 64 + r[0];
			for (unsigned row = 0; row < r[3]; row++)
				__builtin_memset(p + W * row, 220, r[2]);
		}
	}
}

static inline int
venus_benchmark_init(struct venus_benchmark *b, struct venus_pool *p, struct venus_session *s)
{
	if (!b || !p || !s || p->self != p || p->session != s || !p->bound ||
	    p->count != s->count || !p->flush || !p->ram || s->state != VENUS_RUNNING ||
	    s->have_input || s->have_output || s->count > VENUS_SESSION_SLOTS ||
	    !s->config.inputs || !s->config.outputs || s->config.inputs >= s->count ||
	    s->config.outputs > s->count - s->config.inputs)
		return VENUS_HFI_INVALID;
	for (unsigned i = 0; i < s->config.inputs + s->config.outputs; i++) {
		bool input = i < s->config.inputs;
		if (s->slot[i].type != (input ? VENUS_HFI_INPUT : VENUS_HFI_OUTPUT) ||
		    s->slot[i].pending.word[0] || !s->slot[i].bytes ||
		    (input && s->slot[i].bytes < VENUS_HFI_NV12_BYTES))
			return VENUS_HFI_INVALID;
	}
	__builtin_memset(b, 0, sizeof(*b));
	b->limit = VENUS_BENCHMARK_FRAMES;
	b->pool = p;
	b->session = s;
	return VENUS_HFI_OK;
}

/* At most one command. Prioritize priming/recycling outputs, also during drain.
 * Never infer host ownership from the EBD of a different input or an FBD. */
static inline int
venus_benchmark_queue(struct venus_benchmark *b, uint64_t now, uint32_t *kick)
{
	if (!kick) return VENUS_HFI_INVALID;
	*kick = 0;
	if (!b || !b->session || !b->pool || b->received > b->sent ||
	    (!b->streaming && (b->limit > VENUS_BENCHMARK_MAX || b->sent > b->limit)))
		return VENUS_HFI_INVALID;
	if (b->eos) return VENUS_HFI_AGAIN;
	bool end = b->streaming ? b->finish : b->sent == b->limit;
	struct venus_session *s = b->session;
	if (s->state != (b->draining ? VENUS_DRAINING : VENUS_RUNNING))
		return VENUS_HFI_INVALID;
	for (unsigned port = 0; port < (b->draining ? 1u : 2u); port++) {
		bool input = port != 0;
		/* Keep recycling outputs while the picture FIFO is full.
		 * Leave one input completion for the empty EOS buffer. */
		if (input && !end) {
			if (b->sent >= UINT32_MAX - 1) return VENUS_HFI_INVALID;
			if (b->sent - b->received >= VENUS_SESSION_SLOTS) return VENUS_HFI_AGAIN;
		}
		/* Preserve output recycling while waiting. The short and long
		 * paced runs keep at most one unreleased picture in flight. */
		if (input && b->paced && !end && b->sent &&
		    (b->sent > b->returned || now < venus_cadence_due(b->start_us,b->sent)))
			return VENUS_HFI_AGAIN;
		if (input && b->source && !end && !b->prepared) {
			if (b->available && !b->available()) return VENUS_HFI_AGAIN;
			/* A synchronous RAW conversion masks 10-20 ms of HFI events.
			 * Service the previous VCL first when it is running late.
			 * Bound the wait in case firmware needs another input. */
			if (b->sent > b->received) {
				if (!b->wait_since_us) {
					b->wait_since_us = now;
					b->wait_count++;
				}
				if (now - b->wait_since_us < 6000) return VENUS_HFI_AGAIN;
				b->wait_expired++;
			}
			b->wait_since_us = 0;
		}
		uint32_t count = input ? s->config.inputs : s->config.outputs;
		uint32_t *next = input ? &b->next_input : &b->next_output;
		for (uint32_t k = 0; k < count; k++) {
			uint32_t rel = (*next + k) % count;
			uint32_t i = rel + (input ? 0 : s->config.inputs);
			if (b->outstanding[i]) continue;
			bool eos = input && end;
			uint64_t pts = input && !eos ? venus_benchmark_pts(b->sent) : 0;
			if (pts && b->prepared != i + 1) {
				uint32_t size;
				uint8_t *va = venus_pool_buffer(b->pool, s, i, &size);
				if (!va || size < VENUS_HFI_NV12_BYTES) return VENUS_HFI_INVALID;
				if (b->source) {
					int fill = b->source(va,size,b->sent);
					if (fill) return fill;
				} else venus_benchmark_pattern(va, b->sent);
				b->prepared = i + 1;
			}
			int rc = venus_pool_sync(b->pool, s, i);
			if (rc) return rc;
			uint32_t tag = s->next_tag;
			rc = venus_session_queue(s, i, pts, eos, kick);
			if (rc) return rc;
			b->outstanding[i] = tag;
			*next = (rel + 1) % count;
			if (eos) b->draining = true;
			if (pts) {
				if (!b->sent) b->start_us = now;
				b->input_tag[b->sent % VENUS_SESSION_SLOTS] = tag;
				b->sent++;
				b->prepared = 0;
			}
			return VENUS_HFI_OK;
		}
	}
	return VENUS_HFI_AGAIN;
}

/* Check Annex B framing and fingerprint only the VCL NALs. Changes in SEI,
 * headers, start code lengths or trailing zeroes do not create new pictures.
 * This is a transport sanity check, not an H.264 decoder. */
static inline bool
venus_benchmark_vcl(const uint8_t *p, uint32_t n, uint32_t *first, uint64_t *signature)
{
	uint64_t hash = 14695981039346656037ull;
	uint32_t i = 0, type = 0;
	while (i < n && !p[i]) i++;
	if (i < 2 || i == n || p[i++] != 1) return false;
	while (i < n) {
		uint32_t start = i, zeros = 0;
		for (; i < n; i++) {
			if (p[i] == 1 && zeros >= 2) break;
			zeros = p[i] ? 0 : zeros + 1;
		}
		uint32_t end = i - zeros, nal = p[start] & 31;
		if (end <= start + 1 || (p[start] & 0x80) || !nal || nal >= 24) return false;
		if (nal == 1 || nal == 5) {
			if (type && type != nal) return false;
			if (!type) *first = start;
			type = nal;
			for (uint32_t j = start; j < end; j++)
				hash = (hash ^ p[j]) * 1099511628211ull;
		}
		if (i < n && ++i == n) return false;
	}
	*signature = hash;
	return type != 0;
}

/* Call exactly once per successful session_step message, before requeueing.
 * A final FBD may carry both a picture and EOS, or EOS alone. */
static inline int
venus_benchmark_receive(struct venus_benchmark *b, const struct venus_hfi_reply *r, uint64_t now)
{
	if (!b || !b->session || !r) return VENUS_HFI_INVALID;
	struct venus_session *s = b->session;
	bool input = r->type == VENUS_HFI_EMPTY_DONE;
	if (!input && r->type != VENUS_HFI_FILL_DONE) return VENUS_HFI_OK;
	uint32_t tag = input ? r->input_tag : r->output_tag;
	uint32_t i = input ? 0 : s->config.inputs;
	uint32_t end = i + (input ? s->config.inputs : s->config.outputs);
	for (; i < end && s->slot[i].iova != r->iova; i++) {}
	if (i == end || !tag || b->outstanding[i] != tag || s->slot[i].pending.word[0] ||
	    r->error || r->session != s->config.session || (r->flags & VENUS_HFI_DATA_CORRUPT))
		return VENUS_HFI_CORRUPT;
	b->outstanding[i] = 0;
	if (input) {
		b->returned++;
		return VENUS_HFI_OK;
	}
	uint32_t size;
	uint8_t *va = venus_pool_buffer(b->pool, s, i, &size);
	if (!va || r->allocated != size || r->offset > size || r->filled > size - r->offset)
		return VENUS_HFI_CORRUPT;
	if (!r->filled) {
		b->empty++;
	} else if (r->flags & VENUS_HFI_CODEC_CONFIG) {
		if (!b->configs) say("venus-bench: config bytes=%u flags=%#x\n", r->filled, r->flags);
		b->configs++;
	} else {
		uint32_t frame = b->received, first = 0;
		uint32_t expected = frame < b->sent ? b->input_tag[frame % VENUS_SESSION_SLOTS] : 0;
		uint64_t hash;
		const uint8_t *p = va + r->offset;
		bool vcl = venus_benchmark_vcl(p, r->filled, &first, &hash);
		if (frame >= b->sent || r->timestamp_us != venus_benchmark_pts(frame) ||
		    (r->input_tag && r->input_tag != expected) ||
		    now < (frame ? b->last_us : b->start_us) || !vcl) {
			uint64_t prefix = 0;
			for (unsigned j = 0; j < r->filled && j < 8; j++)
				prefix = (prefix << 8) | p[j];
			say("venus-bench: bad FBD frame=%u bytes=%u flags=%#x vcl=%u prefix=%#llx\n",
			    frame, r->filled, r->flags, (unsigned)vcl, (unsigned long long)prefix);
			say("venus-bench: pts=%llu expected_pts=%llu tag=%u expected_tag=%u\n",
			    (unsigned long long)r->timestamp_us, (unsigned long long)venus_benchmark_pts(frame),
			    r->input_tag, expected);
			return VENUS_HFI_CORRUPT;
		}
		if (b->store && !b->store(p,r->filled,frame,now)) return VENUS_HFI_SPACE;
		if (!r->input_tag) b->untagged++;
		if (!frame) {
			b->first_us = now;
			say("venus-bench: first VCL nal=%u header=%#x offset=%u bytes=%u flags=%#x pts=%llu tag=%u\n",
			    p[first] & 31u, (unsigned)p[first], r->offset + first, r->filled, r->flags,
			    (unsigned long long)r->timestamp_us, r->input_tag);
		} else if (now - b->last_us > b->max_gap_us) {
			b->max_gap_us = now - b->last_us;
		}
		/* The diagnostic uniqueness check covers only a fixed prefix.
		 * Validate framing, PTS and tags for the entire movie. */
		if (frame < VENUS_BENCHMARK_MAX) {
			uint32_t j = 0;
			while (j < frame && b->signature[j] != hash) j++;
			if (j == frame) b->distinct++;
			b->signature[frame] = hash;
		}
		if ((p[first] & 31u) == 5) b->idr++;
		b->received++;
		b->bytes += r->filled;
		b->last_us = now;
	}
	if (r->flags & VENUS_HFI_EOS) {
		if (!b->draining || b->eos || s->state != VENUS_EOS) return VENUS_HFI_CORRUPT;
		b->eos_us = now;
		b->eos = true;
	}
	return VENUS_HFI_OK;
}

static inline bool
venus_benchmark_report(const struct venus_benchmark *b)
{
	if (!b || !b->session) return false;
	uint64_t elapsed = b->last_us - b->first_us;
	uint64_t rate = elapsed ? (b->received - 1) * 1000000000ull / elapsed : 0;
	bool ok = b->eos && (b->streaming ? b->finish : b->sent == b->limit) &&
	    b->sent >= 2 && b->received == b->sent &&
	    (b->source || b->distinct == b->sent) && b->idr && elapsed;
	if (b->streaming && b->received > VENUS_BENCHMARK_MAX)
		say("venus-app-window: distinct_prefix=%u\n", (unsigned)VENUS_BENCHMARK_MAX);
	say("venus-bench: sent=%u ebd=%u received=%u distinct=%u idr=%u configs=%u empty=%u untagged=%u\n",
	    b->sent, b->returned, b->received, b->distinct, b->idr, b->configs, b->empty, b->untagged);
	say("venus-bench: start_us=%llu first_us=%llu last_us=%llu eos_us=%llu\n",
	    (unsigned long long)b->start_us, (unsigned long long)b->first_us,
	    (unsigned long long)b->last_us, (unsigned long long)b->eos_us);
	say("venus-bench: bytes=%llu fps_milli=%llu max_gap_us=%llu eos=%u complete=%u\n",
	    (unsigned long long)b->bytes, (unsigned long long)rate,
	    (unsigned long long)b->max_gap_us, (unsigned)b->eos, (unsigned)ok);
	return ok;
}
#endif
