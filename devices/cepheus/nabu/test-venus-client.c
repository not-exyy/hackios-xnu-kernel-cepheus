/* macOS client replay. No device opens: synthetic 420v input and, optionally,
 * one real IMX586 Annex B reply per frame from a saved VNSAVC01 venus.raw. */
#include "venus-io.h"
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int mock_open(const char *, int);
static int mock_close(int);
static int mock_ioctl(int, unsigned long, struct venus_io_frame *);
#define open mock_open
#define ioctl mock_ioctl
#define close mock_close
#define HAKIOS_CEPHEUS_VENUS_APP 1
#include "venus-client.h"
#undef open
#undef ioctl
#undef close

enum { W = 1280, H = 720 };
static uint8_t y[H][W + 32], uv[H/2][W + 64];
static uint8_t annex[VENUS_IO_OUTPUT_MAX];
static uint32_t length, calls, opened, closed;
static enum { BUSY, INTERRUPT, EMPTY, OVERSIZE, INVALID, REPLAY } mode;

static int
mock_open(const char *path, int flags)
{
	assert(!strcmp(path, "/dev/darwin-venus") && flags == (O_RDWR | O_CLOEXEC));
	assert(!opened++);
	if (mode == BUSY) { errno = EBUSY; return -1; }
	return 0; /* fd zero is valid */
}

static int
mock_close(int fd)
{
	assert(!fd && opened == 1 && !closed++);
	return 0;
}

static int
mock_ioctl(int fd, unsigned long code, struct venus_io_frame *request)
{
	assert(!fd && opened == 1 && !closed && code == 0xc0285601u);
	assert(request->version == 1 && request->index == calls++);
	assert(request->input_size == 1417216 && request->output_capacity == 2097152);
	assert(!request->output_size && !request->reserved);
	const uint8_t *in = (const uint8_t *)(uintptr_t)request->input_addr;
	uint8_t *out = (uint8_t *)(uintptr_t)request->output_addr;
	assert(in[0] == y[0][0]);
	if (calls == 1) {
		for (unsigned i = 0; i < H; i++) assert(!memcmp(in + i*W, y[i], W));
		for (unsigned i = H*W; i < 736*W; i++) assert(!in[i]);
		for (unsigned i = 0; i < H/2; i++) assert(!memcmp(in + (736+i)*W, uv[i], W));
		for (unsigned i = (736+H/2)*W; i < (736+368)*W; i++) assert(in[i] == 128);
		for (unsigned i = (736+368)*W; i < request->input_size; i++) assert(!in[i]);
	}
	switch (mode) {
	case INTERRUPT: errno = EINTR; return -1;
	case EMPTY: break;
	case OVERSIZE: request->output_size = request->output_capacity + 1; break;
	case INVALID: memset(out, 0, 4); request->output_size = 4; break;
	case REPLAY: memcpy(out, annex, length); request->output_size = length; break;
	default: assert(0);
	}
	return 0;
}

static CVPixelBufferRef pb;
static CMVideoFormatDescriptionRef fmt;

static CMSampleBufferRef
image(CMTime pts)
{
	CMSampleTimingInfo timing = {CMTimeMake(1, 30), pts, kCMTimeInvalid};
	CMSampleBufferRef sample = NULL;
	assert(!CMSampleBufferCreateReadyWithImageBuffer(NULL, pb, fmt, &timing, &sample));
	CMSetAttachment(sample, CFSTR("test"), kCFBooleanTrue, kCMAttachmentMode_ShouldPropagate);
	return sample;
}

static void
failures(void)
{
	struct venus_client ctx = {0};
	venus_client_close(&ctx);
	assert(!closed);
	CMSampleBufferRef sample = image(kCMTimeZero);
	const int errors[] = {EBUSY, EINTR, EPROTO, EPROTO, EPROTO};
	for (mode = BUSY; mode < REPLAY; mode++) {
		CMSampleBufferRef out = sample;
		assert(venus_client_encode(&ctx, sample, &out) == errors[mode] && !out);
		venus_client_close(&ctx);
		venus_client_close(&ctx);
		assert(opened == 1 && calls == (mode != BUSY) && closed == calls);
		opened = closed = calls = 0;
	}
	CFRelease(sample);
}

/* This hardware profile produces one slice, with SPS + PPS before each IDR.
 * Verify the original NAL bytes independently of venus_avcc_convert. */
static int
check_output(CMSampleBufferRef sample, CMTime pts)
{
	CMTime actual = CMSampleBufferGetPresentationTimeStamp(sample);
	assert(actual.value == pts.value && actual.timescale == pts.timescale);
	assert(!CMTimeCompare(CMSampleBufferGetDecodeTimeStamp(sample), pts));
	assert(!CMTimeCompare(CMSampleBufferGetDuration(sample), CMTimeMake(1, 30)));
	assert(CMGetAttachment(sample, CFSTR("test"), NULL) == kCFBooleanTrue);
	CMVideoFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
	assert(CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_H264);
	assert(length > 5);
	int idr = (annex[4] & 31) == 7;
	CFArrayRef list = CMSampleBufferGetSampleAttachmentsArray(sample, true);
	assert(list && CFArrayGetCount(list) == 1);
	assert((CFDictionaryGetValue(CFArrayGetValueAtIndex(list, 0),
	    kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue) == !idr);
	size_t at = 0;
	for (unsigned i = 0; idr && i < 2; i++) {
		const uint8_t *set;
		size_t n;
		assert(!CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &n, NULL, NULL));
		assert(at + 4 + n <= length && !memcmp(annex + at, "\0\0\0\1", 4));
		assert(!memcmp(annex + at + 4, set, n));
		at += 4 + n;
	}
	while (length && !annex[length - 1]) length--;
	assert(at + 5 <= length && !memcmp(annex + at, "\0\0\0\1", 4));
	assert((annex[at+4] & 31) == (idr ? 5 : 1));
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	uint32_t n;
	assert(CMBlockBufferGetDataLength(block) == length - at);
	assert(!CMBlockBufferCopyDataBytes(block, 0, 4, &n));
	assert(CFSwapInt32BigToHost(n) == length - at - 4);
	char *bytes;
	assert(!CMBlockBufferGetDataPointer(block, 4, NULL, NULL, &bytes));
	assert(!memcmp(bytes, annex + at + 4, length - at - 4));
	return idr;
}

static void
replay(const char *path)
{
	FILE *file = fopen(path, "rb");
	struct { char magic[8]; uint32_t w, h, count, source; uint64_t total; } header;
	assert(file && fread(&header, sizeof(header), 1, file));
	assert(!memcmp(header.magic, "VNSAVC01", 8) && header.w == W && header.h == H &&
	    header.count && header.source == 1);
	mode = REPLAY;
	struct venus_client ctx = {0};
	unsigned idrs = 0;
	for (unsigned i = 0; i < header.count; i++) {
		struct { uint32_t size, index; uint64_t start, end; } record;
		assert(fread(&record, sizeof(record), 1, file) && record.index == i);
		length = record.size;
		assert(length && length <= sizeof(annex) && fread(annex, length, 1, file));
		assert(record.start < INT64_MAX/1000);
		CMTime pts = CMTimeMake((int64_t)record.start * 1000 + 137, 1000000000);
		y[0][0] = (uint8_t)i;
		CMSampleBufferRef input = image(pts), out = NULL;
		assert(!venus_client_encode(&ctx, input, &out) && out);
		if (!i) {
			CMSampleBufferRef duplicate;
			assert(venus_client_encode(&ctx, input, &duplicate) == EINVAL && !duplicate && calls == 1);
		}
		CFRelease(input);
		/* Returned CM storage must outlive both scratch and the last close. */
		memset(ctx.storage + VENUS_IO_OUTPUT_MAX, 0, length);
		if (i + 1 == header.count) venus_client_close(&ctx);
		idrs += check_output(out, pts);
		CFRelease(out);
	}
	assert((uint64_t)ftell(file) == header.total && fgetc(file) == EOF);
	fclose(file);
	venus_client_close(&ctx);
	assert(opened == 1 && closed == 1 && calls == header.count && idrs);
	printf("Venus client replay: %u matching samples, %u IDR, one open/close\n", calls, idrs);
}

int
main(int argc, char **argv)
{
	assert(argc <= 2);
	for (unsigned i = 0; i < H; i++) memset(y[i], (int)i, W);
	for (unsigned i = 0; i < H/2; i++) memset(uv[i], (int)i + 7, W);
	void *planes[] = {y, uv};
	size_t widths[] = {W, W/2}, heights[] = {H, H/2}, strides[] = {sizeof(*y), sizeof(*uv)};
	assert(!CVPixelBufferCreateWithPlanarBytes(NULL, W, H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
	    NULL, 0, 2, planes, widths, heights, strides, NULL, NULL, NULL, &pb));
	assert(!CMVideoFormatDescriptionCreateForImageBuffer(NULL, pb, &fmt));
	failures();
	if (argc == 2) replay(argv[1]);
	CFRelease(fmt);
	CFRelease(pb);
	return 0;
}
