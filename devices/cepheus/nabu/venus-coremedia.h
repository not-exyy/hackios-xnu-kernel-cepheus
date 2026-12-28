/* Userland adapter for the non-reordering AVC path. One zeroed instance per
 * track. Caller owns each returned sample, and must close the adapter at EOS
 * or on error. Keep orientation on the MOV track, never rotate these pixels. */
#ifndef CEPHEUS_VENUS_COREMEDIA_H
#define CEPHEUS_VENUS_COREMEDIA_H
#include "venus-output.h"
#include <CoreMedia/CoreMedia.h>

struct venus_cm {
	CMVideoFormatDescriptionRef format;
	uint32_t frames;
	CMTime last_pts;
	struct venus_avcc config;
};

static inline void
venus_cm_close(struct venus_cm *c)
{
	if (c->format) CFRelease(c->format);
	*c = (struct venus_cm){0};
}

static inline int
venus_cm_timing_ok(const struct venus_cm *c, CMTime pts, CMTime duration)
{
	return CMTIME_IS_NUMERIC(pts) && pts.timescale > 0 &&
	    (!c->frames || CMTimeCompare(pts, c->last_pts) > 0) &&
	    (CMTIME_IS_INVALID(duration) || (CMTIME_IS_NUMERIC(duration) &&
	    duration.timescale > 0 && duration.value > 0));
}

/* Preserve the source CMTime, including its time scale. Copy the AVCC bytes
 * into CoreMedia storage so neither the HFI slot nor scratch stays pinned. */
static inline CMSampleBufferRef
venus_cm_frame_at(struct venus_cm *c, const struct venus_avcc *cfg,
    const struct venus_avcc_sample *picture, const uint8_t *bytes, size_t available,
    CMTime pts, CMTime duration)
{
	if (!c || !cfg || !cfg->started || !picture || !bytes || !picture->bytes ||
	    picture->bytes > available || !picture->slices || c->frames == UINT32_MAX ||
	    !venus_cm_timing_ok(c, pts, duration) ||
	    !cfg->sps_bytes || cfg->sps_bytes > sizeof(cfg->sps) ||
	    !cfg->pps_bytes || cfg->pps_bytes > sizeof(cfg->pps))
		return NULL;
	if (!c->format) {
		const uint8_t *params[] = {cfg->sps, cfg->pps};
		size_t lengths[] = {cfg->sps_bytes, cfg->pps_bytes};
		if (!picture->idr || CMVideoFormatDescriptionCreateFromH264ParameterSets(
		    kCFAllocatorDefault, 2, params, lengths, 4, &c->format)) return NULL;
		CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(c->format);
		if (size.width != 1280 || size.height != 720) {
			venus_cm_close(c);
			return NULL;
		}
		c->config = *cfg;
	} else if (cfg->sps_bytes != c->config.sps_bytes || cfg->pps_bytes != c->config.pps_bytes ||
	    __builtin_memcmp(cfg->sps, c->config.sps, cfg->sps_bytes) ||
	    __builtin_memcmp(cfg->pps, c->config.pps, cfg->pps_bytes)) return NULL;
	size_t n = picture->bytes;
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	CMSampleTimingInfo timing = {duration, pts, pts};
	if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, n, kCFAllocatorDefault,
	    NULL, 0, n, kCMBlockBufferAssureMemoryNowFlag, &block)) return NULL;
	OSStatus err = CMBlockBufferReplaceDataBytes(bytes, block, 0, n);
	if (!err) err = CMSampleBufferCreateReady(kCFAllocatorDefault, block, c->format, 1, 1, &timing, 1, &n, &sample);
	CFRelease(block);
	if (err) return NULL;
	if (!picture->idr) {
		CFArrayRef list = CMSampleBufferGetSampleAttachmentsArray(sample, true);
		if (!list || CFArrayGetCount(list) != 1) {
			CFRelease(sample);
			return NULL;
		}
		CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(list, 0),
		    kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
	}
	c->last_pts = pts;
	c->frames++;
	return sample;
}

/* The offline HFI output adapter supplies numbered frames in microseconds. */
static inline CMSampleBufferRef
venus_cm_frame(struct venus_cm *c, const struct venus_avcc *cfg,
    const struct venus_output_sample *picture, const uint8_t *bytes, size_t available, CMTime duration)
{
	if (!c || !picture || !picture->number || picture->number != c->frames + 1 ||
	    picture->pts_us > INT64_MAX) return NULL;
	return venus_cm_frame_at(c, cfg, &picture->avcc, bytes, available,
	    CMTimeMake((int64_t)picture->pts_us, 1000000), duration);
}
#endif
