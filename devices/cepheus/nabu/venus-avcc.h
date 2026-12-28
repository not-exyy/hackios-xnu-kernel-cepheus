/* H.264 Annex B to avc1 samples for the progressive Mi 9 recording path. */
#ifndef CEPHEUS_VENUS_AVCC_H
#define CEPHEUS_VENUS_AVCC_H

#include <stddef.h>
#include <stdint.h>

enum {
	VENUS_AVCC_FRAME = 0,
	VENUS_AVCC_CONFIG = 1,   /* Parameter sets only. Do not enqueue a sample. */
	VENUS_AVCC_INVALID = -1,
	VENUS_AVCC_SPACE = -2,   /* Retry this buffer with sample.bytes of space. */
	VENUS_AVCC_CHANGED = -3  /* New format. End the track before starting another. */
};

/* Zero once per track. After CONFIG or FRAME these are owned copies with the
 * NAL header and without the start code. Use {sps, pps}, {sps_bytes, pps_bytes}
 * and a 4-byte length field in CMVideoFormatDescriptionCreateFromH264ParameterSets.
 * Check that call and the resulting dimensions before handing samples to MOV. */
struct venus_avcc {
	size_t sps_bytes, pps_bytes;
	uint8_t sps[1024], pps[1024];
	uint32_t started;
};

struct venus_avcc_sample {
	size_t bytes;
	uint32_t slices, idr;
};

/* Pass an immutable, CPU-visible copy of exactly the filled range and flags
 * from one successful HFI FILL_DONE. Keep state, result, input and output
 * disjoint. Only FRAME supplies bytes to mux, with the original timestamp.
 * The first picture must be an IDR. In-band SPS/PPS are removed from avc1.
 *
 * This checks framing and picture identity for progressive Baseline/Main
 * without slice groups. Completeness depends on the producer's END_FRAME.
 * Detecting damage inside coded macroblocks requires an H.264 decoder.
 * On failure discard the picture. After any loss restart at an IDR. */
int venus_avcc_convert(struct venus_avcc *track, const uint8_t *input, size_t bytes,
    uint32_t flags, uint8_t *output, size_t capacity, struct venus_avcc_sample *sample);

#endif
