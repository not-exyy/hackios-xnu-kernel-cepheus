/*
 * macOS. Compressed bytes and PTS from a saved software AVC recording.
 * Synthetic HFI peer and Annex B framing. Does not read/write the phone.
 * clang -O2 -fobjc-arc -Wno-deprecated-declarations -framework AVFoundation \
 *   -framework Foundation -framework CoreMedia -framework CoreFoundation \
 *   venus-hfi.c venus-session.c venus-avcc.c venus-output.c test-venus-output.m -o "$out/check"
 */
#import <AVFoundation/AVFoundation.h>
#include "venus-coremedia.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d, frame %u: %s\n", __LINE__, out.frames, #x); exit(1); } } while (0)

enum { SID = 17, SIZE = 2097152, OFFSET = 37, INPUT = 0, OUTPUT = 4 };
static uint32_t mem[VENUS_HFI_SHARED_BYTES / 4], rx[VENUS_HFI_RX_BYTES / 4], kick;
static uint8_t view[SIZE], dst[SIZE];
static struct venus_session session;
static struct venus_output out;
static struct venus_hfi_reply reply;

/* The fixture never reaches ring wrap, which test-venus-hfi.c covers. */
static void
post(const uint32_t *p)
{
	uint32_t *mq = mem + 86;
	CHECK(mq[12] == mq[13] && mq[13] + p[0]/4 < 204800);
	memcpy(mem + 114 + 204800 + mq[13], p, p[0]);
	mq[13] += p[0] / 4;
}

static void
begin(void)
{
	struct venus_hfi h;
	const struct venus_session_config c = { VENUS_IOVA_FIRST, SID, 6000000, 1, 4, 4 };
	CHECK(!venus_hfi_init(&h, mem, sizeof(mem), c.queues_iova));
	CHECK(!venus_session_init(&session, &h, &c));
	for (unsigned i = 0; i < 64 && session.state != VENUS_RUNNING; i++) {
		if (session.state == VENUS_BIND)
			for (unsigned j = 0; j < session.count; j++)
				CHECK(!venus_session_bind(&session, j, 0x30000000 + j*SIZE, SIZE));
		switch (session.expected) {
		case 0:
			break;
		case VENUS_HFI_SYS_INIT_DONE:
			post((uint32_t[]){28, 0x20001, 0, 1, 0x1009, 0, 2});
			break;
		case VENUS_HFI_OPEN_DONE:
			post((uint32_t[]){24, 0x20006, SID, 0, 0, 0});
			break;
		case VENUS_HFI_PROPERTY:
			post((uint32_t[]){84, 0x221009, SID, 1, 0x202001,
			    1, 1417216, 0, 4, 4, 4, 0, 4096,
			    2, SIZE, 0, 4, 4, 4, 0, 4096});
			break;
		default:
			post((uint32_t[]){16, session.expected, SID, 0});
		}
		CHECK(!venus_session_step(&session, rx, sizeof(rx), &reply, &kick));
		mem[84] = mem[85];
	}
	CHECK(!venus_output_init(&out, &session));
}

/* Return input memory independently of the picture, reusing it for every
 * submission. The returned picture must still match that exact input. */
static uint32_t
submit(uint64_t pts, uint32_t eos)
{
	CHECK(!venus_output_queue(&out, INPUT, pts, eos, &kick) && kick);
	const uint32_t *etb = mem + 114 + mem[84];
	uint32_t tag = etb[12];
	mem[84] = mem[85];
	uint32_t ebd[20] = {80, 0x221007, SID, 0, 0, 0, tag, etb[13]};
	post(ebd);
	CHECK(!venus_output_step(&out, rx, sizeof(rx), &reply, &kick) && !out.held.type);
	return tag;
}

static uint32_t
complete(uint32_t bytes, uint64_t pts, uint32_t tag, uint32_t flags)
{
	CHECK(!venus_output_queue(&out, OUTPUT, 0, 0, &kick) && kick);
	const uint32_t *ftb = mem + 114 + mem[84];
	uint32_t iova = ftb[8];
	mem[84] = mem[85];
	post((uint32_t[]){76, 0x221008, SID, pts >> 32, (uint32_t)pts, 0, flags,
	    0, 0, 0, OFFSET, ftb[5], bytes, tag, ftb[7], 0, iova, 0, 0});
	CHECK(!venus_output_step(&out, rx, sizeof(rx), &reply, &kick));
	CHECK(out.held_slot == OUTPUT && out.held.type == VENUS_HFI_FILL_DONE);
	return iova;
}

static void
configure(CMFormatDescriptionRef fmt)
{
	size_t used = 0;
	for (unsigned i = 0; i < 2; i++) {
		const uint8_t *p;
		size_t n, count;
		int prefix;
		CHECK(!CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &p, &n, &count, &prefix));
		CHECK(count == 2 && prefix == 4 && n < 1024);
		memcpy(view + OFFSET + used, "\0\0\0\1", 4);
		memcpy(view + OFFSET + used + 4, p, n);
		used += 4 + n;
	}
	uint32_t iova = complete((uint32_t)used, 0, 0, VENUS_HFI_CODEC_CONFIG);
	struct venus_output_sample sample;
	CHECK(venus_output_take(&out, iova, view, SIZE, NULL, 0, &sample) == VENUS_AVCC_CONFIG);
	CHECK(!out.frames && !sample.number && !out.count && !sample.avcc.bytes);
}

static void
negative(uint32_t iova, size_t n)
{
	struct venus_output_sample sample;
	/* Probe bad ticket and CPU mapping without consuming the good result. */
	CHECK(out.count >= 2);
	for (unsigned i = 0; i < 7; i++) {
		struct venus_output probe = out;
		if (i == 0) probe.held.input_tag++;
		if (i == 1) probe.held.timestamp_us++;
		if (i == 2) probe.held.offset = SIZE;
		if (i == 5) { /* Valid next ticket, received out of order. */
			probe.held.input_tag = probe.fifo[1].input_tag;
			probe.held.timestamp_us = probe.fifo[1].pts_us;
		}
		if (i == 6) probe.held.flags |= VENUS_HFI_EOS;
		int rc = venus_output_take(&probe, i == 3 ? iova + 4096 : iova, view,
		    i == 4 ? SIZE - 1 : SIZE, dst, SIZE, &sample);
		CHECK(rc == VENUS_AVCC_INVALID && probe.failed && !probe.frames && !sample.avcc.bytes);
	}
	CHECK(venus_output_take(&out, iova, view, SIZE, dst, n-1, &sample) == VENUS_AVCC_SPACE);
	CHECK(sample.avcc.bytes == n && out.held.type && !out.frames && out.count >= 2);
	CHECK(venus_output_queue(&out, OUTPUT, 0, 0, &kick) == VENUS_HFI_AGAIN && !kick);
	CHECK(venus_output_step(&out, rx, sizeof(rx), &reply, &kick) == VENUS_HFI_INVALID);
}

struct queued {
	CMSampleBufferRef sb;
	uint64_t pts;
	uint32_t tag;
};

static uint32_t count, syncs;
static uint64_t total;
static struct venus_cm sink;
static AVAssetWriter *writer;
static AVAssetWriterInput *track;

static void
deliver(struct queued item)
{
	CMSampleBufferRef sb = item.sb;
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sb);
	struct venus_output_sample sample;
	uint64_t pts = item.pts;
	uint32_t tag = item.tag;
	size_t n = CMBlockBufferGetDataLength(block);
	CHECK(n && n < SIZE - OFFSET);
	uint8_t *p = view + OFFSET;
	CHECK(!CMBlockBufferCopyDataBytes(block, 0, n, p));
	/* Replace each four-byte length in place, keeping the EBSP untouched. */
	for (size_t pos = 0; pos < n;) {
		CHECK(n-pos >= 4);
		uint32_t len;
		memcpy(&len, p + pos, 4);
		len = CFSwapInt32BigToHost(len);
		CHECK(len && len <= n-pos-4);
		memcpy(p + pos, "\0\0\0\1", 4);
		pos += 4 + len;
	}
	p[n] = 0xff;
	CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sb, false);
	int sync = !attachments || !CFArrayGetCount(attachments) ||
	    CFDictionaryGetValue(CFArrayGetValueAtIndex(attachments, 0),
	    kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
	uint32_t iova = complete((uint32_t)n, pts, tag, VENUS_HFI_END_FRAME | (sync ? VENUS_HFI_SYNC : 0));
	if (!count) negative(iova, n);
	CHECK(venus_output_take(&out, iova, view, SIZE, dst, SIZE, &sample) == VENUS_AVCC_FRAME);
	CHECK(sample.pts_us == pts && sample.number == count + 1 && sample.avcc.bytes == n);
	CHECK(sample.avcc.idr == (uint32_t)sync && !sample.eos);
	CHECK(!CMBlockBufferCopyDataBytes(block, 0, n, p) && !memcmp(dst, p, n));
	CMTime duration = CMSampleBufferGetDuration(sb);
	CHECK(!venus_cm_frame(&sink, &out.track, &sample, dst, n - 1, duration));
	CMSampleBufferRef ready = venus_cm_frame(&sink, &out.track, &sample, dst, n, duration);
	CHECK(ready && !venus_cm_frame(&sink, &out.track, &sample, dst, n, duration));
	CHECK(CMSampleBufferGetPresentationTimeStamp(ready).value == (int64_t)pts);
	memset(dst, 0, n);
	CHECK(!CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(ready), 0, n, dst));
	CHECK(!memcmp(dst, p, n));
	if (writer) {
		for (unsigned i = 0; i < 5000 && !track.readyForMoreMediaData; ++i)
			[NSThread sleepForTimeInterval:0.001];
		CHECK(track.readyForMoreMediaData && [track appendSampleBuffer:ready]);
	}
	CFRelease(ready);
	CHECK(venus_output_take(&out, iova, view, SIZE, dst, SIZE, &sample) == VENUS_AVCC_INVALID);
	count++;
	syncs += sync;
	total += n;
	CFRelease(sb);
}

static void
replay(NSString *path)
{
	AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:nil];
	NSArray<AVAssetTrack *> *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
	CHECK(tracks.count == 1);
	if (writer) {
		track = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil
		    sourceFormatHint:(__bridge CMFormatDescriptionRef)tracks[0].formatDescriptions.firstObject];
		track.transform = tracks[0].preferredTransform;
		track.mediaTimeScale = 1000000;
		CHECK([writer canAddInput:track]);
		[writer addInput:track];
		CHECK([writer startWriting]);
		[writer startSessionAtSourceTime:kCMTimeZero];
	}
	AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
	AVAssetReaderTrackOutput *video = [AVAssetReaderTrackOutput
	    assetReaderTrackOutputWithTrack:tracks[0] outputSettings:nil];
	CHECK(reader && [reader canAddOutput:video]);
	[reader addOutput:video];
	CHECK([reader startReading]);
	begin();
	memset(view, 0xa5, sizeof(view));
	/* Keep up to three real pictures in flight. EMPTY_DONE permits the
	 * same input slot to be submitted again before the first FILL_DONE. */
	struct queued pending[3];
	uint32_t sent = 0;
	CMSampleBufferRef sb;
	struct venus_output_sample sample;
	while ((sb = [video copyNextSampleBuffer])) @autoreleasepool {
		CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sb);
		if (!block && !CMSampleBufferGetNumSamples(sb)) {
			CFRelease(sb);
			continue;
		}
		CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
		CHECK(block && fmt && CMSampleBufferGetNumSamples(sb) == 1);
		CHECK(CMFormatDescriptionGetMediaSubType(fmt) == kCMVideoCodecType_H264);
		CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
		CHECK(dim.width == 1280 && dim.height == 720);
		if (!sent) configure(fmt);
		CMTime t = CMTimeConvertScale(CMSampleBufferGetPresentationTimeStamp(sb),
		    1000000, kCMTimeRoundingMethod_Default);
		CHECK(CMTIME_IS_NUMERIC(t) && t.value >= 0);
		uint64_t pts = (uint64_t)t.value;
		pending[sent % 3] = (struct queued){ sb, pts, submit(pts, 0) };
		if (++sent - count == 3)
			deliver(pending[count % 3]);
		CHECK(out.count == sent - count);
	}
	CHECK(reader.status == AVAssetReaderStatusCompleted && sent > 2);
	uint32_t tag = submit(0, 1);
	while (count < sent)
		deliver(pending[count % 3]);
	CHECK(syncs && !out.count && sink.frames == sent);
	if (writer) {
		[track markAsFinished];
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		[writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
		CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)));
		CHECK(writer.status == AVAssetWriterStatusCompleted);
	}
	venus_cm_close(&sink);
	uint32_t iova = complete(0, 0, tag, VENUS_HFI_EOS);
	CHECK(venus_output_take(&out, iova, view, SIZE, NULL, 0, &sample) == VENUS_OUTPUT_EMPTY);
	CHECK(!sample.number && !sample.avcc.bytes && sample.eos && session.state == VENUS_EOS);
	printf("Offline synthetic HFI / software MOV: %u matching samples, %u IDR, %llu bytes, EOS.\n",
	    count, syncs, (unsigned long long)total);
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		CHECK(argc == 2 || argc == 3);
		if (argc == 3) {
			NSString *dest = [NSString stringWithUTF8String:argv[2]];
			CHECK(![[NSFileManager defaultManager] fileExistsAtPath:dest]);
			writer = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:dest]
			    fileType:AVFileTypeQuickTimeMovie error:NULL];
			CHECK(writer);
		}
		replay([NSString stringWithUTF8String:argv[1]]);
	}
	return 0;
}
