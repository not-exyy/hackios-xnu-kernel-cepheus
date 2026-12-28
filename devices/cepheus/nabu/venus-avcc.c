#include "venus-avcc.h"
#include "venus-hfi.h"
#include <string.h>

struct nal {
	const uint8_t *p;
	size_t n;
};

/* A run of zeroes before 01 includes the Annex B prefix and any padding.
 * The bytes of the EBSP itself (including 00 00 03) survive unchanged. */
static int
next_nal(const uint8_t *src, size_t size, size_t *at, struct nal *nal)
{
	size_t i = *at;
	while (i < size && !src[i]) i++;
	if (i - *at < 2 || i == size || src[i] != 1)
		return 0;
	size_t first = ++i, zeros = 0;
	for (; i < size; i++) {
		if (!src[i]) {
			zeros++;
			continue;
		}
		if (zeros >= 2 && src[i] == 1) break;
		if (zeros > 2 || (zeros == 2 && (src[i] == 2 ||
		    (src[i] == 3 && (i + 1 == size || src[i + 1] > 3)))))
			return 0;
		zeros = 0;
	}
	*at = i == size ? size : i - zeros;
	nal->p = src + first;
	nal->n = i - zeros - first;
	if (nal->n < 2 || (nal->p[0] & 0x80)) return 0;
	/* A prevention byte needs a following payload byte. */
	const uint8_t *end = nal->p + nal->n;
	return nal->n < 4 || end[-3] || end[-2] || end[-1] != 3;
}

/* Only the headers need a bit reader. Skip emulation prevention bytes here,
 * never in the data copied into the sample or the format description. */
struct bits {
	struct nal nal;
	size_t pos;
	unsigned byte, left, bad;
};

static unsigned
read_bits(struct bits *b, unsigned count)
{
	unsigned value = 0;
	while (count--) {
		if (!b->left) {
			const uint8_t *p = b->nal.p;
			if (b->pos < b->nal.n && b->pos >= 3 && p[b->pos] == 3 &&
			    !p[b->pos - 1] && !p[b->pos - 2]) b->pos++;
			if (b->pos >= b->nal.n) {
				b->bad = 1;
				return 0;
			}
			b->byte = p[b->pos++];
			b->left = 8;
		}
		value = (value << 1) | ((b->byte >> --b->left) & 1);
	}
	return value;
}

static unsigned
ue(struct bits *b)
{
	unsigned zeros = 0;
	while (!read_bits(b, 1)) {
		if (b->bad || ++zeros > 30) {
			b->bad = 1;
			return 0;
		}
	}
	return ((1u << zeros) - 1) + read_bits(b, zeros);
}

static int
valid_sei(struct nal nal)
{
	/* Payload lengths count bytes after emulation prevention removal. */
	struct bits b = { .nal = nal, .pos = 1 };
	if (nal.n < 4 || nal.p[nal.n - 1] != 0x80) return 0;
	while (b.pos < nal.n - 1) {
		while (read_bits(&b, 8) == 255) {}
		size_t length = 0;
		unsigned value;
		do {
			value = read_bits(&b, 8);
			if (b.bad || value > nal.n - length) return 0;
			length += value;
		} while (value == 255);
		if (length >= nal.n - b.pos) return 0;
		for (size_t i = 0; i < length; i++) read_bits(&b, 8);
		if (b.bad) return 0;
	}
	return b.pos == nal.n - 1;
}

static int
valid_filler(struct nal nal)
{
	for (size_t i = 1; i < nal.n - 1; i++)
		if (nal.p[i] != 0xff) return 0;
	return nal.p[nal.n - 1] == 0x80;
}

struct syntax {
	unsigned frame_bits, poc_bits, delta, pps_id, blocks;
};

static int
parameters(struct nal sps, struct nal pps, struct syntax *s)
{
	if (sps.n < 5 || pps.n < 2 || (sps.p[1] != 66 && sps.p[1] != 77))
		return 0;
	struct bits b = { .nal = sps, .pos = 4 };
	unsigned id = ue(&b);
	s->frame_bits = ue(&b) + 4;
	unsigned poc = ue(&b);
	s->poc_bits = poc == 0 ? ue(&b) + 4 : 0;
	if (id > 31 || s->frame_bits > 16 || (poc != 0 && poc != 2) || s->poc_bits > 16)
		return 0;
	ue(&b);            /* max_num_ref_frames */
	read_bits(&b, 1);  /* gaps_in_frame_num_value_allowed_flag */
	unsigned width = ue(&b) + 1;
	unsigned height = ue(&b) + 1;
	if (width > 256 || height > 256 || !read_bits(&b, 1)) return 0; /* progressive */
	s->blocks = width * height;
	read_bits(&b, 1);  /* direct_8x8_inference_flag */
	if (read_bits(&b, 1))
		for (unsigned i = 0; i < 4; i++) ue(&b);
	read_bits(&b, 1);  /* vui_parameters_present_flag */
	if (b.bad) return 0;
	b = (struct bits){ .nal = pps, .pos = 1 };
	s->pps_id = ue(&b);
	if (s->pps_id > 255 || ue(&b) != id) return 0;
	read_bits(&b, 1);  /* entropy_coding_mode_flag */
	s->delta = read_bits(&b, 1);
	if (ue(&b) != 0) return 0; /* no slice groups */
	ue(&b); ue(&b);    /* reference counts */
	read_bits(&b, 3);  /* weighted prediction */
	ue(&b); ue(&b); ue(&b); /* signed offsets, skipped */
	read_bits(&b, 3);
	return !b.bad;
}

struct picture {
	unsigned first, type, frame, idr_id, poc, delta, reference;
};

static int
slice(struct nal nal, const struct syntax *s, int idr, int first, struct picture *prev)
{
	struct bits b = { .nal = nal, .pos = 1 };
	struct picture p = {0};
	p.first = ue(&b);
	p.type = ue(&b);
	if (p.first >= s->blocks || p.type > 9 || ue(&b) != s->pps_id) return 0;
	p.type %= 5;
	if (p.type > 2 || (idr && p.type != 2)) return 0;
	p.reference = !!(nal.p[0] & 0x60);
	p.frame = read_bits(&b, s->frame_bits);
	if (idr) p.idr_id = ue(&b);
	if (s->poc_bits) {
		p.poc = read_bits(&b, s->poc_bits);
		if (s->delta) p.delta = ue(&b);
	}
	if (b.bad || b.pos == nal.n || (idr && (p.frame || p.idr_id > 65535))) return 0;
	if (first) {
		if (p.first != 0) return 0;
	} else if (p.first <= prev->first || p.type != prev->type || p.frame != prev->frame ||
	    p.idr_id != prev->idr_id || p.poc != prev->poc || p.delta != prev->delta ||
	    p.reference != prev->reference) {
		return 0;
	}
	*prev = p;
	return 1;
}

int
venus_avcc_convert(struct venus_avcc *track, const uint8_t *input, size_t bytes,
    uint32_t flags, uint8_t *output, size_t capacity, struct venus_avcc_sample *sample)
{
	if (!sample) return VENUS_AVCC_INVALID;
	*sample = (struct venus_avcc_sample){0};
	int config = !!(flags & VENUS_HFI_CODEC_CONFIG);
	if (!track || !input || !bytes || bytes > UINT32_MAX ||
	    track->sps_bytes > sizeof(track->sps) || track->pps_bytes > sizeof(track->pps) ||
	    (flags & VENUS_HFI_DATA_CORRUPT) || (!config && !(flags & VENUS_HFI_END_FRAME)))
		return VENUS_AVCC_INVALID;

	struct nal sps = {track->sps, track->sps_bytes}, pps = {track->pps, track->pps_bytes}, nal;
	struct syntax syntax;
	struct picture picture;
	size_t at = 0, needed = 0;
	uint32_t slices = 0, idr = 0;
	int saw_sps = 0, saw_pps = 0;
	while (at < bytes) {
		size_t start = at;
		if (!next_nal(input, bytes, &at, &nal)) return VENUS_AVCC_INVALID;
		unsigned type = nal.p[0] & 31, ref = nal.p[0] & 0x60;
		if (type == 7 || type == 8) {
			struct nal *dest = type == 7 ? &sps : &pps;
			if (slices || !ref || nal.n > (type == 7 ? sizeof(track->sps) : sizeof(track->pps)))
				return VENUS_AVCC_INVALID;
			if (dest->n && (dest->n != nal.n || memcmp(dest->p, nal.p, nal.n)))
				return VENUS_AVCC_CHANGED;
			*dest = nal;
			if (type == 7) saw_sps = 1;
			else saw_pps = 1;
			continue;
		}
		if (config) return VENUS_AVCC_INVALID;
		if (type == 1 || type == 5) {
			if (!slices) {
				if (!parameters(sps, pps, &syntax)) return VENUS_AVCC_INVALID;
				idr = type == 5;
			}
			if (idr != (type == 5) || (idr && !ref) || !slice(nal, &syntax, idr, !slices, &picture))
				return VENUS_AVCC_INVALID;
			slices++;
		} else if (ref || !((type == 6 && !slices && valid_sei(nal)) ||
		    (type == 9 && !start && nal.n == 2 && (nal.p[1] & 31) == 16) ||
		    (type == 12 && valid_filler(nal)))) {
			return VENUS_AVCC_INVALID;
		}
		if (needed > UINT32_MAX - 4 || nal.n > UINT32_MAX - 4 - needed)
			return VENUS_AVCC_INVALID;
		needed += 4 + nal.n;
	}
	if (config) {
		if (!saw_sps || !saw_pps || !parameters(sps, pps, &syntax)) return VENUS_AVCC_INVALID;
	} else {
		if (!slices || (!idr && (!track->started || (flags & VENUS_HFI_SYNC))))
			return VENUS_AVCC_INVALID;
		if (capacity < needed) {
			sample->bytes = needed;
			return VENUS_AVCC_SPACE;
		}
		uintptr_t dst = (uintptr_t)output, src = (uintptr_t)input;
		if (!output || (dst < src ? src - dst < needed : dst - src < bytes))
			return VENUS_AVCC_INVALID;
		/* Input is stable and all sizes and headers passed the first pass. */
		size_t written = 0;
		at = 0;
		while (at < bytes) {
			if (!next_nal(input, bytes, &at, &nal)) return VENUS_AVCC_INVALID;
			unsigned type = nal.p[0] & 31;
			if (type == 7 || type == 8) continue;
			if (needed - written < 4 || nal.n > needed - written - 4) return VENUS_AVCC_INVALID;
			for (unsigned i = 0; i < 4; i++)
				output[written++] = (uint8_t)(nal.n >> (24 - 8 * i));
			memcpy(output + written, nal.p, nal.n);
			written += nal.n;
		}
		if (written != needed) return VENUS_AVCC_INVALID;
		track->started = 1;
		*sample = (struct venus_avcc_sample){written, slices, idr};
	}
	if (saw_sps) {
		memcpy(track->sps, sps.p, sps.n);
		track->sps_bytes = sps.n;
	}
	if (saw_pps) {
		memcpy(track->pps, pps.p, pps.n);
		track->pps_bytes = pps.n;
	}
	return config ? VENUS_AVCC_CONFIG : VENUS_AVCC_FRAME;
}
