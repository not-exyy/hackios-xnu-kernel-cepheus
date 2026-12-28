/* Offline 24B156 compressor model. Use the actual hook, ObjC signatures,
 * serial emitter and CoreMedia inputs. No device or codec is opened. */
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <assert.h>

#define HAKIOS_CEPHEUS_VIDEO 1
#define HAKIOS_CEPHEUS_CAMERA 1
#define HAKIOS_CEPHEUS_REAR 1
#define HAKIOS_CEPHEUS_VENUS_APP 1
#include "venus-client.h"

static unsigned attempts, fail_at, closes, frames;
static unsigned expected_sink[32], submitted, received;
static int
mock_encode(struct venus_client *ctx, CMSampleBufferRef input, CMSampleBufferRef *out)
{
	assert(CMSampleBufferGetImageBuffer(input));
	assert(ctx->cm.frames == frames);
	if (++attempts == fail_at) return EIO;
	ctx->cm.frames = ++frames;
	assert(submitted < sizeof(expected_sink) / sizeof(*expected_sink));
	expected_sink[submitted++] = frames;
	*out = (CMSampleBufferRef)CFRetain(input);
	return 0;
}

static void
mock_close(struct venus_client *ctx)
{
	closes++;
	frames = 0;
	venus_client_close(ctx);
}

/* Keep the injected constructor and its console logging offline. */
static ssize_t mock_write(__unused int fd, __unused const void *buf, size_t n) { return (ssize_t)n; }
#define write mock_write
#define venus_client_encode mock_encode
#define venus_client_close mock_close
#define open(...) (-1)
#define access(...) (-1)
#include "../../../components/camera/src/inject_capture.c"
#undef access
#undef open
#undef write
#undef venus_client_close
#undef venus_client_encode

unsigned cepheus_active_avc_cores(void) { return 0; }
OSStatus hakios_camera_device_create(__unused CFAllocatorRef a, __unused CFDictionaryRef o, __unused void **p)
{
	abort();
}

static dispatch_queue_t emitter;
static char events[32];
static unsigned count;
static void record(char event)
{
	dispatch_assert_queue(emitter);
	assert(count < sizeof(events) - 1);
	events[count++] = event;
}

/* CameraUI mirrors the front viewfinder independently. Its scaler uses
 * the same 90-degree portrait turn as the unmirrored MOV after the ISP. */
@interface PreviewScaler : NSObject
@property(nonatomic) int rotationDegrees;
@end
@implementation PreviewScaler @end

static void
mock_crop(__unused id self, __unused SEL selector, int mode)
{
	assert(mode == 0);
}

static void
check_preview_rotation(void)
{
	PreviewScaler *scaler = [PreviewScaler new];
	original_set_crop_mode = mock_crop;
	const int rotations[] = {270, 90, 0, 180};
	for (unsigned i = 0; i < sizeof(rotations) / sizeof(*rotations); i++) {
		stitcher_rotation = rotations[i];
		scaler.rotationDegrees = -1;
		set_crop_mode(scaler, NULL, 1);
		assert(scaler.rotationDegrees == (rotations[i] == 270 ? 90 : rotations[i]));
	}
	[scaler release];
}

@interface BWNodeError : NSObject @end
@implementation BWNodeError
+ (id)newError:(int)code sourceNode:(id)node
{
	assert(node && code == kVTVideoEncoderMalfunctionErr);
	return [self new];
}
@end

static void
mock_sink(__unused id self, __unused SEL selector, CMSampleBufferRef sample, __unused id input)
{
	assert(sample);
	assert(__atomic_load_n(&movie_sink_frames, __ATOMIC_RELAXED) == expected_sink[received++]);
	record('V');
}

@interface BWNodeOutput : NSObject @end
@implementation BWNodeOutput
- (void)emitSampleBuffer:(CMSampleBufferRef)sample { movie_render(self, _cmd, sample, nil); }
- (void)emitNodeError:(id)error { assert(error); record('E'); }
@end

@interface BWVideoCompressorNode : NSObject {
	dispatch_queue_t _emitterQueue;
	NSDictionary *_compressionSettings;
	BWNodeOutput *_output;
}
@property(nonatomic, retain) NSDictionary *compressionPropertiesOverrides;
@end

@implementation BWVideoCompressorNode
- (id)init
{
	self = [super init];
	_emitterQueue = emitter;
	_compressionSettings = [@{@"AVVideoWidthKey": @1280, @"AVVideoHeightKey": @720, @"AVVideoCodecKey": @"avc1"} retain];
	_output = [BWNodeOutput new];
	return self;
}
- (id)output { return _output; }
- (CFStringRef)alternateCompressionSettingsKey { return CFSTR("Movie"); }
- (void)setPrioritizeEncodingSpeedOverQuality:(bool)value { (void)value; }
- (void)didReachEndOfDataForConfigurationID:(id)config input:(id)input { (void)config; (void)input; }
- (void)suspendResources {}
- (void)dealloc
{
	[_output release];
	[_compressionSettings release];
	[_compressionPropertiesOverrides release];
	[super dealloc];
}
- (void)renderSampleBuffer:(CMSampleBufferRef)sample forInput:(id)input
{
	(void)input;
	char event = CMSampleBufferGetImageBuffer(sample) ? 'S' : 'M';
	dispatch_async(_emitterQueue, ^{ record(event); });
}
@end

int main(void)
{
	@autoreleasepool {
		emitter = dispatch_queue_create("test.venus.emitter", DISPATCH_QUEUE_SERIAL);
		check_preview_rotation();
		avc_init();
		original_movie_render = mock_sink;
		assert(original_compress && venus_app_queue);
		BWVideoCompressorNode *node = [BWVideoCompressorNode new];
		CMSampleBufferRef markers[5], image;
		for (unsigned i = 0; i < 5; i++)
			assert(!CMSampleBufferCreateReady(NULL, NULL, NULL, 0, 0, NULL, 0, NULL, &markers[i]));
		/* Two no-image inputs, only the first has recording settings. No Start. */
		CMSetAttachment(markers[0], CFSTR("RecordingVideoSettings"),
		    (CFDictionaryRef)@{@"Movie": @{@"AVVideoCodecKey": @"avc1"}}, kCMAttachmentMode_ShouldPropagate);
		CMSetAttachment(markers[2], CFSTR("FileWriterAction"),
		    (CFDictionaryRef)@{@"Stop": @YES}, kCMAttachmentMode_ShouldPropagate);
		CMSetAttachment(markers[3], CFSTR("FileWriterAction"),
		    (CFDictionaryRef)@{@"StreamForcedOff": @YES}, kCMAttachmentMode_ShouldPropagate);
		CMSetAttachment(markers[4], CFSTR("FileWriterAction"),
		    (CFDictionaryRef)@{@"Start": @YES}, kCMAttachmentMode_ShouldPropagate);
		CVPixelBufferRef pb;
		CMVideoFormatDescriptionRef fmt;
		CMSampleTimingInfo timing = { CMTimeMake(1, 30), kCMTimeZero, kCMTimeInvalid };
		assert(!CVPixelBufferCreate(NULL, 1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &pb));
		assert(!CMVideoFormatDescriptionCreateForImageBuffer(NULL, pb, &fmt));
		assert(!CMSampleBufferCreateReadyWithImageBuffer(NULL, pb, fmt, &timing, &image));

		/* Input digits are marker indices, i is an image, x a stream
		 * stop without a FileWriterAction, s/e/d node teardown. Output records
		 * markers (M), original compressor (S), Venus (V) and graph error (E). */
		const struct { const char *input, *expected; unsigned fail, calls, closes; } cases[] = {
			{"01ii2", "MMVVM", 0, 2, 1},  /* normal */
			{"01i0i2", "MMSMSM", 1, 1, 1}, /* same first image falls back, no retry */
			{"01iii2", "MMVEM", 2, 2, 1}, /* one error, no software splice */
			{"01ii1xx2", "MMVVMM", 0, 2, 1}, /* stream stop, duplicate and later Stop */
			{"i0i2", "SMSM", 0, 0, 0},    /* late marker cannot take over */
			{"01ii1x01i1x01i1x", "MMVVMMMVMMMVM", 0, 4, 3}, /* same node, no Stop */
			{"0ii0ix0ix", "MSSMSMV", 1, 2, 2}, /* fallback releases its choice too */
			{"0iiix0iix", "MVEMVV", 2, 4, 2}, /* driver error, then fresh stream */
			{"0xix4i3", "MSMVM", 0, 1, 1}, /* abandoned marker, then explicit Start */
			{"0is0ie0id0ix", "MVMVMVMV", 0, 4, 4},
		};
		for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
			count = attempts = closes = submitted = received = 0;
			fail_at = cases[i].fail;
			for (const char *p = cases[i].input; *p; p++) {
				if (*p == 'x') {
					cepheus_venus_recording_stopped();
					assert(!venus_app.owner && !CFDictionaryGetCount(venus_app_choices));
				} else if (*p == 's') {
					[node suspendResources];
				} else if (*p == 'e') {
					[node didReachEndOfDataForConfigurationID:nil input:nil];
				} else if (*p == 'd') {
					[node release];
					node = [BWVideoCompressorNode new];
				} else [node renderSampleBuffer:*p == 'i' ? image : markers[*p - '0'] forInput:nil];
			}
			dispatch_sync(emitter, ^{});
			events[count] = 0;
			assert(!strcmp(events, cases[i].expected) && attempts == cases[i].calls);
			assert(closes == cases[i].closes && !venus_app.owner);
			assert(!CFDictionaryGetCount(venus_app_choices));
			assert(received == submitted);
		}
		[node release];
		for (unsigned i = 0; i < 5; i++) CFRelease(markers[i]);
		CFRelease(image);
		CFRelease(fmt);
		CVPixelBufferRelease(pb);
		dispatch_release(emitter);
		puts("Camera preview rotation, repeat movies, teardown, fallback and error ordering passed");
	}
}
