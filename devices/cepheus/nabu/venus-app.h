/* Included by inject_capture.c for the three-camera 720p movie profile.
 * CMCapture 24B156 sends FileWriterAction markers through the compressor
 * as well as images. Keep its marker handling and VT preparation intact.
 * Encoded pictures join the same serial _emitterQueue as those markers,
 * dropped samples and the end-of-configuration message. */
#ifndef CEPHEUS_VENUS_APP_H
#define CEPHEUS_VENUS_APP_H
#ifndef HAKIOS_CEPHEUS_REAR_PAIR
#error "Venus movies require the Mi 9 rear camera profile"
#endif

#include "venus-client.h"
#include <VideoToolbox/VTErrors.h>
#include <dispatch/dispatch.h>

static Ivar venus_app_queue;
static SEL venus_app_output, venus_app_emit, venus_app_new_error, venus_app_emit_error;
static Class venus_app_error_class;
static void (*venus_app_end_original)(id, SEL, id, id);
static void (*venus_app_suspend_original)(id, SEL);
static void (*venus_app_dealloc_original)(id, SEL);

/* One active sensor, one encoder. A node gets one decision per movie:
 * true means a recording marker arrived, false means decided (including
 * software fallback). The stream's end must invalidate *all* decisions,
 * even for nodes that no longer own a client. Use pointer keys without
 * retaining or messaging the nodes. dealloc removes a key before reuse. */
static CFMutableDictionaryRef venus_app_choices;
static pthread_mutex_t venus_app_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	id owner;
	struct venus_client client;
	unsigned failed_after;
} venus_app;

static void
venus_app_close_locked(id self, const char *reason)
{
	if (venus_app.owner != self) return;
	unsigned frames = venus_app.failed_after ? venus_app.failed_after : venus_app.client.cm.frames;
	if (!venus_app.failed_after) venus_client_close(&venus_app.client);
	venus_app.owner = nil;
	venus_app.failed_after = 0;
	say("venus-app: close frames=%u reason=%s\n", frames, reason);
}

/* 24B156 sends an empty marker without FileWriterAction on this route.
 * The stream then clears VideoRecordingInProgress after its last picture.
 * The compressor may be reused without Stop, suspend or end-of-data. */
void
cepheus_venus_recording_stopped(void)
{
	pthread_mutex_lock(&venus_app_lock);
	if (venus_app.owner) venus_app_close_locked(venus_app.owner, "stream");
	if (venus_app_choices) CFDictionaryRemoveAllValues(venus_app_choices);
	pthread_mutex_unlock(&venus_app_lock);
}

static void
venus_app_close(id self, const char *reason)
{
	pthread_mutex_lock(&venus_app_lock);
	CFDictionaryRemoveValue(venus_app_choices, self);
	venus_app_close_locked(self, reason);
	pthread_mutex_unlock(&venus_app_lock);
}

static void
venus_app_end(id self, SEL selector, id config, id input)
{
	venus_app_close(self, "eod");
	venus_app_end_original(self, selector, config, input);
}

static void
venus_app_suspend(id self, SEL selector)
{
	venus_app_close(self, "suspend");
	venus_app_suspend_original(self, selector);
}

static void
venus_app_dealloc(id self, SEL selector)
{
	venus_app_close(self, "dealloc");
	venus_app_dealloc_original(self, selector);
}

static bool
venus_app_eligible(CFDictionaryRef settings, CFDictionaryRef base)
{
	/* compress_video already resolved alternateCompressionSettingsKey. */
	if (!settings || CFGetTypeID(settings) != CFDictionaryGetTypeID()) return false;
	CFStringRef codec = CFDictionaryGetValue(settings, CFSTR("AVVideoCodecKey"));
	int32_t w = video_setting(settings, CFSTR("AVVideoWidthKey"));
	int32_t h = video_setting(settings, CFSTR("AVVideoHeightKey"));
	if (base && !w && !h) {
		w = video_setting(base, CFSTR("AVVideoWidthKey"));
		h = video_setting(base, CFSTR("AVVideoHeightKey"));
	}
	return codec && CFEqual(codec, CFSTR("avc1")) && w == 1280 && h == 720;
}

/* The sample owns its AVCC bytes independently of the client. Transfer
 * its +1 to the queue. No source pixel buffer is kept for the writer. */
static void
venus_app_enqueue(dispatch_queue_t queue, id output, CMSampleBufferRef sample, unsigned frame, id error)
{
	((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("retain"));
	dispatch_async(queue, ^{
		if (sample) {
			/* Count from one per movie, in emitter order. Stream teardown
			 * can run before the preceding movie's final samples drain. */
			if (frame == 1) __atomic_store_n(&movie_sink_frames, 0, __ATOMIC_RELAXED);
			((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(output, venus_app_emit, sample);
			if (frame == 1 || frame % 60 == 0) {
				CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
				say("venus-app: video=%u bytes=%zu pts=%lld/%d\n", frame,
				    CMSampleBufferGetTotalSampleSize(sample), (long long)pts.value, pts.timescale);
			}
			CFRelease(sample);
		} else {
			((void (*)(id, SEL, id))objc_msgSend)(output, venus_app_emit_error, error);
			((void (*)(id, SEL))objc_msgSend)(error, sel_registerName("release"));
		}
		((void (*)(id, SEL))objc_msgSend)(output, sel_registerName("release"));
	});
}

/* true consumes an image. false leaves the sample untouched for VT or
 * for the node's normal handling of a Start, Pause, Resume, Stop, etc. */
static bool
venus_app_render(id self, CMSampleBufferRef sample, CFDictionaryRef settings, CFDictionaryRef base)
{
	if (!venus_app_queue || !sample) return false;
	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
	bool image = pb && CVPixelBufferGetPixelFormatType(pb);
	pthread_mutex_lock(&venus_app_lock);
	bool consumed = venus_app.owner == self;
	if (!image || !consumed) {
		CFBooleanRef choice = CFDictionaryGetValue(venus_app_choices, self);
		if (image && choice == kCFBooleanFalse) goto done;
		/* In the first live run the video settings preceded the stream's
		 * VideoRecordingInProgress edge. There can be several empty
		 * markers before the image and only the first has the settings. */
		CFDictionaryRef action = CMGetAttachment(sample, CFSTR("FileWriterAction"), NULL);
		if (action && CFGetTypeID(action) != CFDictionaryGetTypeID()) action = NULL;
		bool start = action && CFDictionaryContainsKey(action, CFSTR("Start"));
		bool stop = action && (CFDictionaryContainsKey(action, CFSTR("Stop")) ||
		    CFDictionaryContainsKey(action, CFSTR("Terminate")) ||
		    CFDictionaryContainsKey(action, CFSTR("StreamForcedOff")));
		bool video = CMGetAttachment(sample, CFSTR("RecordingVideoSettings"), NULL) != NULL;
		bool movie = CMGetAttachment(sample, CFSTR("RecordingSettings"), NULL) != NULL;
		bool eligible = venus_app_eligible(settings, base);
		bool armed = choice == kCFBooleanTrue || (start || video || movie);
		if (!image) {
			consumed = false;
			say("venus-app: marker action=%d start=%d stop=%d video=%d movie=%d avc720=%d decided=%d\n",
			    !!action, start, stop, video, movie, eligible, choice == kCFBooleanFalse);
			if (stop) {
				venus_app_close_locked(self, "stop");
				CFDictionaryRemoveValue(venus_app_choices, self);
			} else if (!choice && armed) {
				CFDictionarySetValue(venus_app_choices, self, kCFBooleanTrue);
			}
			goto done;
		}
		/* Lock the choice before calling the driver, including on failure.
		 * The two CFBoolean constants live for the process lifetime. */
		CFDictionarySetValue(venus_app_choices, self, kCFBooleanFalse);
		say("venus-app: first armed=%d avc720=%d busy=%d pixel=%#x size=%zux%zu\n",
		    armed, eligible, !!venus_app.owner, (unsigned)CVPixelBufferGetPixelFormatType(pb),
		    CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb));
		if (!armed || !eligible || stop || venus_app.owner) goto done;
		venus_app.owner = self;
		consumed = true;
		say("venus-app: start 1280x720 avc1\n");
	}
	if (venus_app.failed_after) goto done;
	id output = ((id (*)(id, SEL))objc_msgSend)(self, venus_app_output);
	dispatch_queue_t queue = (dispatch_queue_t)object_getIvar(self, venus_app_queue);
	CMSampleBufferRef encoded = NULL;
	unsigned previous = venus_app.client.cm.frames;
	int rc = output && queue ? venus_client_encode(&venus_app.client, sample, &encoded) : ENODEV;
	if (!rc) {
		venus_app_enqueue(queue, output, encoded, previous + 1, nil);
	} else if (!previous) {
		/* The original render gets this very same first frame. */
		say("venus-app: fallback rc=%d\n", rc);
		venus_app_close_locked(self, "fallback");
		if (queue) dispatch_async(queue, ^{
			__atomic_store_n(&movie_sink_frames, 0, __ATOMIC_RELAXED);
		});
		consumed = false;
	} else {
		/* Never splice a different encoder's SPS/PPS into a live track. */
		say("venus-app: error frames=%u rc=%d\n", previous, rc);
		venus_client_close(&venus_app.client);
		venus_app.failed_after = previous;
		if (output && queue) {
			id error = ((id (*)(id, SEL, int, id))objc_msgSend)((id)venus_app_error_class,
			    venus_app_new_error, kVTVideoEncoderMalfunctionErr, self);
			if (error) venus_app_enqueue(queue, output, NULL, 0, error);
		}
	}
done:
	pthread_mutex_unlock(&venus_app_lock);
	return consumed;
}

static Method
venus_app_method(Class cls, const char *name, const char *types)
{
	SEL selector = sel_registerName(name);
	Method m = class_getInstanceMethod(cls, selector);
	return types_are(m, types) && m != class_getInstanceMethod(class_getSuperclass(cls), selector) ? m : NULL;
}

static void
venus_app_init(Class cls)
{
	Class output = objc_getClass("BWNodeOutput");
	Ivar queue = class_getInstanceVariable(cls, "_emitterQueue");
	const char *queue_type = queue ? ivar_getTypeEncoding(queue) : NULL;
	Method end = venus_app_method(cls, "didReachEndOfDataForConfigurationID:input:", "v@:@@");
	Method suspend = venus_app_method(cls, "suspendResources", "v@:");
	Method dealloc = venus_app_method(cls, "dealloc", "v@:");
	venus_app_output = sel_registerName("output");
	venus_app_emit = sel_registerName("emitSampleBuffer:");
	venus_app_error_class = objc_getClass("BWNodeError");
	venus_app_new_error = sel_registerName("newError:sourceNode:");
	venus_app_emit_error = sel_registerName("emitNodeError:");
	Method emit = output ? class_getInstanceMethod(output, venus_app_emit) : NULL;
	if (end && suspend && dealloc && alternate_key && queue_type &&
	    !strcmp(queue_type, "@\"NSObject<OS_dispatch_queue>\"") &&
	    types_are(class_getInstanceMethod(cls, venus_app_output), "@@:") &&
	    types_are(emit, "v@:^{}") && strstr(method_getTypeEncoding(emit), "^{opaqueCMSampleBuffer") &&
	    venus_app_error_class && types_are(class_getClassMethod(venus_app_error_class, venus_app_new_error), "@@:i@") &&
	    types_are(class_getInstanceMethod(output, venus_app_emit_error), "v@:@") &&
	    (venus_app_choices = CFDictionaryCreateMutable(NULL, 0, NULL, NULL))) {
		venus_app_end_original = (typeof(venus_app_end_original))method_getImplementation(end);
		venus_app_suspend_original = (typeof(venus_app_suspend_original))method_getImplementation(suspend);
		venus_app_dealloc_original = (typeof(venus_app_dealloc_original))method_getImplementation(dealloc);
		method_setImplementation(end, (IMP)venus_app_end);
		method_setImplementation(suspend, (IMP)venus_app_suspend);
		method_setImplementation(dealloc, (IMP)venus_app_dealloc);
		venus_app_queue = queue;
	}
	say("venus-app: configuration=%d\n", !!venus_app_queue);
}
#endif
