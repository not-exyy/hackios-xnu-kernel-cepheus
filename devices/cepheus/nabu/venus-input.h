/* Diagnostic only. Sample the actual BWVideoCompressorNode input before
 * the ordinary encoder takes it. Do not retain, modify or retime the frame. */
#include "venus-hfi.h"
#include <CoreVideo/CoreVideo.h>
#include <stdlib.h>

static void
venus_sample_input(CMSampleBufferRef sample, unsigned seq)
{
	CVPixelBufferRef pb = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
	if (!pb) {
		say("venus-input: sample=%u no_image=1\n", seq);
		return;
	}
	if (CVPixelBufferGetPlaneCount(pb) != 2 || CVPixelBufferGetWidth(pb) != 1280 ||
	    CVPixelBufferGetHeight(pb) != 720 || CVPixelBufferGetPixelFormatType(pb) !=
	    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
		say("venus-input: sample=%u unsupported fourcc=%#x\n", seq,
		    pb ? (unsigned)CVPixelBufferGetPixelFormatType(pb) : 0);
		return;
	}
	size_t y = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	if (y < 1280 || uv < 1280 || y > 16384 || uv > 16384 ||
	    CVPixelBufferGetHeightOfPlane(pb, 0) < 720 || CVPixelBufferGetHeightOfPlane(pb, 1) < 360) return;
	uint8_t *frame = malloc(VENUS_HFI_NV12_BYTES);
	if (!frame) return;
	if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		free(frame);
		return;
	}
	const uint8_t *a = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	const uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
	int rc = venus_hfi_pack_planes(frame, VENUS_HFI_NV12_BYTES, a, (uint32_t)(y * 720), (uint32_t)y,
	    b, (uint32_t)(uv * 360), (uint32_t)uv);
	uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t;
	unsigned passed = 0;
	if (!rc) {
		for (unsigned i = 0; i < 720; i++)
			passed += !memcmp(a + i * y, frame + i * 1280, 1280);
		for (unsigned i = 0; i < 360; i++)
			passed += !memcmp(b + i * uv, frame + VENUS_HFI_UV_OFFSET + i * 1280, 1280);
	}
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	free(frame);
	say("venus-input: sample=%u 420v strides=%u,%u bytes=%u pack_us=%llu rows=%u/1080 rc=%d software=1\n",
	    seq, (unsigned)y, (unsigned)uv, (unsigned)VENUS_HFI_NV12_BYTES,
	    (unsigned long long)(elapsed / 1000), passed, rc);
}
