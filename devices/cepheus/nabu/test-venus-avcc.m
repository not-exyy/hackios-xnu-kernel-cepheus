/* macOS, offline. Compare compressed samples from a software-encoded MOV.
 * The HFI flags and Annex B framing here are supplied by the test. */
#import <AVFoundation/AVFoundation.h>
#include "venus-avcc.h"
#include "venus-hfi.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

static void
append_nal(NSMutableData *stream, const uint8_t *nal, size_t size, int short_code)
{
	static const uint8_t code[] = {0, 0, 0, 1};
	[stream appendBytes:code + short_code length:4 - short_code];
	[stream appendBytes:nal length:size];
}

static NSData *
configuration(CMFormatDescriptionRef fmt)
{
	NSMutableData *data = [NSMutableData data];
	for (size_t i = 0; i < 2; i++) {
		const uint8_t *p;
		size_t bytes, count;
		int prefix;
		CHECK(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &p, &bytes, &count, &prefix) == noErr);
		CHECK(prefix == 4 && count == 2 && bytes && (p[0] & 31) == 7 + i);
		append_nal(data, p, bytes, i == 1);
	}
	return data;
}

static void
format_check(const struct venus_avcc *track, CMFormatDescriptionRef fmt)
{
	const uint8_t *sets[] = {track->sps, track->pps};
	size_t sizes[] = {track->sps_bytes, track->pps_bytes};
	CMVideoFormatDescriptionRef created = NULL;
	CHECK(CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault,
	    2, sets, sizes, 4, &created) == noErr && created);
	CMVideoDimensions actual = CMVideoFormatDescriptionGetDimensions(created);
	CMVideoDimensions expected = CMVideoFormatDescriptionGetDimensions(fmt);
	CHECK(actual.width == expected.width && actual.height == expected.height);
	CHECK([configuration(created) isEqualToData:configuration(fmt)]);
	CFRelease(created);
}

static void
baseline(void)
{
	/* A 16x16 Baseline I_PCM macroblock, POC type 2, no VUI. Exercise the
	 * separate sequence-header path as well as a 3-byte start code. */
	static const uint8_t config[] = {0,0,0,1, 0x67,0x42,0xc0,0x1f,0xda,0x79,
	    0,0,1, 0x68,0xce,0x38,0x80};
	uint8_t au[7 + 384 + 1] = {0,0,1, 0x65,0xb8,0x48,0x68};
	memset(au + 7, 16, 256);
	memset(au + 7 + 256, 128, 128);
	au[sizeof(au) - 1] = 0x80;
	uint8_t output[sizeof(au) + 1];
	struct venus_avcc track = {0};
	struct venus_avcc_sample s;
	CHECK(venus_avcc_convert(&track, config, sizeof(config), VENUS_HFI_CODEC_CONFIG,
	    NULL, 0, &s) == VENUS_AVCC_CONFIG);
	CHECK(!s.bytes && !s.slices && !track.started);
	CHECK(venus_avcc_convert(&track, au, sizeof(au), VENUS_HFI_END_FRAME, output, sizeof(output),
	    &s) == VENUS_AVCC_FRAME);
	CHECK(s.bytes == sizeof(output) && s.slices == 1 && s.idr);
	const uint8_t expected_prefix[4] = {0, 0, 1, 0x85};
	CHECK(!memcmp(output, expected_prefix, 4) && !memcmp(output + 4, au + 3, sizeof(au) - 3));
	const uint8_t *sets[] = {track.sps, track.pps};
	size_t sizes[] = {track.sps_bytes, track.pps_bytes};
	CMVideoFormatDescriptionRef fmt = NULL;
	CHECK(CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault,
	    2, sets, sizes, 4, &fmt) == noErr && fmt);
	CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
	CHECK(dim.width == 16 && dim.height == 16);
	CFRelease(fmt);
	/* A second first_mb_in_slice=0 starts another picture. Reject it even
	 * if both IDRs share the same frame_num, PPS, IDR id and timestamp. */
	uint8_t doubled[2 * sizeof(au)];
	memcpy(doubled, au, sizeof(au));
	memcpy(doubled + sizeof(au), au, sizeof(au));
	CHECK(venus_avcc_convert(&track, doubled, sizeof(doubled), VENUS_HFI_END_FRAME, output, sizeof(output),
	    &s) == VENUS_AVCC_INVALID);
}

static void
negative_tests(NSData *config, NSData *au, size_t expected)
{
	struct venus_avcc track = {0};
	struct venus_avcc_sample s;
	uint32_t frame = VENUS_HFI_END_FRAME, cfg = VENUS_HFI_CODEC_CONFIG;
	NSMutableData *out = [NSMutableData dataWithLength:expected * 2];
	uint8_t *dst = out.mutableBytes;
	memset(dst, 0xaa, out.length);
	CHECK(venus_avcc_convert(&track, config.bytes, config.length, frame, dst, out.length, &s) < 0);
	CHECK(venus_avcc_convert(&track, au.bytes, au.length, frame, dst, out.length, &s) < 0);
	CHECK(venus_avcc_convert(&track, config.bytes, config.length, cfg, NULL, 0, &s) == VENUS_AVCC_CONFIG);
	CHECK(!s.bytes && !s.slices && !track.started);
	struct venus_avcc saved = track;
	CHECK(venus_avcc_convert(&track, au.bytes, au.length, 0, dst, out.length, &s) < 0);
	CHECK(venus_avcc_convert(&track, au.bytes, au.length, frame | VENUS_HFI_DATA_CORRUPT, dst, out.length, &s) < 0);
	CHECK(venus_avcc_convert(&track, au.bytes, au.length, cfg, dst, out.length, &s) < 0);
	CHECK(venus_avcc_convert(&track, au.bytes, au.length, frame, dst, expected - 1, &s) == VENUS_AVCC_SPACE);
	CHECK(s.bytes == expected && !s.slices);
	NSMutableData *bad = [au mutableCopy];
	[bad appendData:au]; /* two pictures */
	CHECK(venus_avcc_convert(&track, bad.bytes, bad.length, frame, dst, out.length, &s) < 0);
	bad = [config mutableCopy];
	((uint8_t *)bad.mutableBytes)[5] ^= 1;
	CHECK(venus_avcc_convert(&track, bad.bytes, bad.length, cfg, NULL, 0, &s) == VENUS_AVCC_CHANGED);
	bad = [au mutableCopy];
	CHECK(venus_avcc_convert(&track, bad.bytes, bad.length, frame, bad.mutableBytes, bad.length, &s) < 0);
	const uint8_t invalid[][9] = {
		{0,0,1}, {0,0,1,0x65}, {0,0,1,0xe5,0xb8,0x80},
		{0,0,1,0x65,0,0,1}, {0,0,1,0x65,0,0,3,4},
		{0,0,1,0x65,0,0,2,1}, {1,0,0,1,0x65,0x88},
		{0,0,1,0x09,0x10}, {0,0,1,6,1,1,0xff,0x80}
	};
	for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); i++) {
		CHECK(venus_avcc_convert(&track, invalid[i], sizeof(invalid[i]), frame, dst, out.length, &s) < 0);
		CHECK(!s.bytes && !s.slices);
	}
	CHECK(!memcmp(&saved, &track, sizeof(track)));
	for (size_t i = 0; i < out.length; i++) CHECK(dst[i] == 0xaa);
	CHECK(venus_avcc_convert(&track, au.bytes, au.length, frame, dst, expected, &s) == VENUS_AVCC_FRAME);
	CHECK(s.idr && s.slices && s.bytes == expected);
}

static void
roundtrip(NSString *path)
{
	AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:nil];
	NSArray<AVAssetTrack *> *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
	CHECK(tracks.count == 1);
	AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
	AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:tracks[0]
	    outputSettings:nil];
	CHECK(reader && [reader canAddOutput:output]);
	[reader addOutput:output];
	CHECK([reader startReading]);
	struct venus_avcc track = {0};
	unsigned samples = 0, syncs = 0, slices = 0, multi = 0;
	CMSampleBufferRef sample;
	while ((sample = [output copyNextSampleBuffer])) @autoreleasepool {
		CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
		CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
		if (!block && !CMSampleBufferGetNumSamples(sample)) {
			CFRelease(sample); /* empty edit boundary */
			continue;
		}
		CHECK(fmt && block && CMFormatDescriptionGetMediaSubType(fmt) == kCMVideoCodecType_H264);
		CHECK(CMSampleBufferGetNumSamples(sample) == 1);
		size_t n = CMBlockBufferGetDataLength(block);
		NSMutableData *original = [NSMutableData dataWithLength:n];
		CHECK(CMBlockBufferCopyDataBytes(block, 0, n, original.mutableBytes) == noErr);
		const uint8_t *data = original.bytes;
		NSMutableData *au = [NSMutableData data];
		unsigned count = 0, idr = 0;
		for (size_t off = 0; off < n;) {
			CHECK(n - off >= 4);
			size_t size = ((size_t)data[off] << 24) | (data[off + 1] << 16) |
			    (data[off + 2] << 8) | data[off + 3];
			off += 4;
			CHECK(size && size <= n - off);
			unsigned type = data[off] & 31;
			if (type == 5 || type == 1) count++;
			if (type == 5) idr = 1;
			append_nal(au, data + off, size, count & 1);
			off += size;
		}
		CHECK(count);
		if (!samples) {
			CHECK(idr);
			negative_tests(configuration(fmt), au, n);
		}
		if (idr) {
			NSData *config = configuration(fmt);
			[au replaceBytesInRange:NSMakeRange(0, 0) withBytes:config.bytes length:config.length];
		}
		const uint8_t trailing[] = {0, 0};
		[au appendBytes:trailing length:sizeof(trailing)];
		NSMutableData *result = [NSMutableData dataWithLength:n];
		struct venus_avcc_sample s;
		if (!idr && samples == syncs) {
			struct venus_avcc fresh = track;
			fresh.started = 0;
			CHECK(venus_avcc_convert(&fresh, au.bytes, au.length, VENUS_HFI_END_FRAME,
			    result.mutableBytes, n, &s) == VENUS_AVCC_INVALID);
		}
		int status = venus_avcc_convert(&track, au.bytes, au.length,
		    VENUS_HFI_END_FRAME | (idr ? VENUS_HFI_SYNC : 0), result.mutableBytes, n, &s);
		if (status) fprintf(stderr, "sample %u status %d\n", samples, status);
		CHECK(status == VENUS_AVCC_FRAME && s.bytes == n && s.slices == count && s.idr == idr);
		CHECK([original isEqualToData:result]);
		if (idr) format_check(&track, fmt);
		samples++;
		syncs += idr;
		slices += count;
		multi += count > 1;
		CFRelease(sample);
	}
	CHECK(reader.status == AVAssetReaderStatusCompleted && samples && syncs && samples > syncs && multi);
	printf("Software MOV roundtrip OK, %u samples, %u IDR, %u slices, %u multislice. No hardware encoding.\n",
	    samples, syncs, slices, multi);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		CHECK(argc == 2);
		baseline();
		roundtrip([NSString stringWithUTF8String:argv[1]]);
	}
	return 0;
}
