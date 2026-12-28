/* One serialized cameracaptured client per movie. Start with zeroed storage,
 * stop submitting on any error, and close at EOS or teardown. */
#ifndef CEPHEUS_VENUS_CLIENT_H
#define CEPHEUS_VENUS_CLIENT_H
#ifdef HAKIOS_CEPHEUS_VENUS_APP

#include "venus-io.h"
#include "venus-coremedia.h"
#include <CoreVideo/CoreVideo.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Each retained NAL has at least a three-byte start code and two bytes of
 * payload. Converting that code to a four-byte length can add one byte. */
enum { VENUS_CLIENT_AVCC_MAX = VENUS_IO_OUTPUT_MAX + VENUS_IO_OUTPUT_MAX / 5 };
_Static_assert(VENUS_IO_INPUT_SIZE == VENUS_HFI_NV12_BYTES, "Venus NV12 ABI");
_Static_assert(VENUS_CLIENT_AVCC_MAX >= VENUS_IO_INPUT_SIZE, "shared scratch");

struct venus_client {
	struct venus_cm cm;
	struct venus_avcc track;
	uint8_t *storage;
	int fd;
};

static inline void
venus_client_close(struct venus_client *ctx)
{
	if (!ctx) return;
	if (ctx->storage && ctx->fd >= 0) close(ctx->fd);
	free(ctx->storage);
	venus_cm_close(&ctx->cm);
	*ctx = (struct venus_client){0};
}

static inline int
venus_client_pack(CVPixelBufferRef pb, uint8_t *dst)
{
	enum { W = VENUS_HFI_STRIDE, H = VENUS_HFI_HEIGHT };
	if (!pb || CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
	    CVPixelBufferGetWidth(pb) != W || CVPixelBufferGetHeight(pb) != H ||
	    CVPixelBufferGetPlaneCount(pb) != 2 || CVPixelBufferGetWidthOfPlane(pb, 0) < W ||
	    CVPixelBufferGetWidthOfPlane(pb, 1) < W/2 || CVPixelBufferGetHeightOfPlane(pb, 0) < H ||
	    CVPixelBufferGetHeightOfPlane(pb, 1) < H/2) return EINVAL;
	size_t y = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
	size_t uv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	if (y < W || uv < W || y > UINT32_MAX/H || uv > UINT32_MAX/(H/2)) return EINVAL;
	if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly)) return EIO;
	int rc = venus_hfi_pack_planes(dst, VENUS_IO_INPUT_SIZE,
	    CVPixelBufferGetBaseAddressOfPlane(pb, 0), (uint32_t)(y * H), (uint32_t)y,
	    CVPixelBufferGetBaseAddressOfPlane(pb, 1), (uint32_t)(uv * (H/2)), (uint32_t)uv);
	if (CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly)) return EIO;
	return rc == VENUS_HFI_OK ? 0 : EINVAL;
}

/* Return zero and a retained sample, or an errno and no sample. Release the
 * source pixel lock before opening the device or waiting for the encoder.
 * Never retry a failed ioctl, even on EINTR: the input may have been used. */
static inline int
venus_client_encode(struct venus_client *ctx, CMSampleBufferRef input, CMSampleBufferRef *out)
{
	if (!out) return EINVAL;
	*out = NULL;
	if (!ctx || !input || !CMSampleBufferDataIsReady(input) ||
	    CMSampleBufferGetNumSamples(input) != 1 || ctx->cm.frames == UINT32_MAX) return EINVAL;
	CMTime pts = CMSampleBufferGetPresentationTimeStamp(input);
	CMTime duration = CMSampleBufferGetDuration(input);
	/* A live image can arrive before the following timestamp is known. */
	if (CMTIME_IS_NUMERIC(duration) && !duration.value) duration = kCMTimeInvalid;
	if (!venus_cm_timing_ok(&ctx->cm, pts, duration)) return EINVAL;

	if (!ctx->storage) {
		ctx->fd = -1;
		ctx->storage = malloc(VENUS_IO_OUTPUT_MAX + VENUS_CLIENT_AVCC_MAX);
		if (!ctx->storage) return ENOMEM;
	}
	uint8_t *annex = ctx->storage, *scratch = annex + VENUS_IO_OUTPUT_MAX;
	int rc = venus_client_pack(CMSampleBufferGetImageBuffer(input), scratch);
	if (rc) return rc;
	if (ctx->fd < 0) {
		ctx->fd = open("/dev/" VENUS_IO_DEVICE, O_RDWR | O_CLOEXEC);
		if (ctx->fd < 0) return errno;
	}
	struct venus_io_frame frame = {
		.version = VENUS_IO_VERSION, .index = ctx->cm.frames,
		.input_addr = (uintptr_t)scratch, .output_addr = (uintptr_t)annex,
		.input_size = VENUS_IO_INPUT_SIZE, .output_capacity = VENUS_IO_OUTPUT_MAX
	};
	if (ioctl(ctx->fd, VENUS_IOC_ENCODE, &frame) < 0) return errno;
	if (!frame.output_size || frame.output_size > VENUS_IO_OUTPUT_MAX) return EPROTO;

	/* copyin has completed. Reuse the packed NV12 area for AVCC. */
	struct venus_avcc_sample picture;
	if (venus_avcc_convert(&ctx->track, annex, frame.output_size, VENUS_HFI_END_FRAME,
	    scratch, VENUS_CLIENT_AVCC_MAX, &picture) != VENUS_AVCC_FRAME) return EPROTO;
	*out = venus_cm_frame_at(&ctx->cm, &ctx->track, &picture, scratch,
	    VENUS_CLIENT_AVCC_MAX, pts, duration);
	if (!*out) return EIO;
	CMPropagateAttachments(input, *out);
	return 0;
}

#endif
#endif
