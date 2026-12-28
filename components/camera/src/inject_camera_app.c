/*
 * libhakios-camapp.dylib: Camera.app's preview given a size (iOS 26/27; etc/inject.conf names Camera).
 *
 * The preview is an AVSpatialOverCaptureVideoPreviewLayer whose one sublayer shows the session's image queue
 * (contents a CASlotProxy). AVFoundation sizes that sublayer from the over-capture geometry: the wide camera's
 * frame within the ultra wide's, from their base zoom factors -- and there is one camera here, whose camera
 * information has no base zoom factor (cameracaptured's preview stitcher reads it as 0 too). The size came out
 * 0x0 at the layer's centre (a layer dump on com.hakios.layers, logs/041316-run.log in hakios-sm7325): the frames
 * reached the image queue about 8 a second, cameracaptured and the window server did their work, and the preview
 * was black. A sublayer of the preview layer given an empty or NaN size takes the preview layer's bounds instead:
 * the picture fills the preview, as AVLayerVideoGravityResizeAspectFill would with one camera.
 */
#include <CoreFoundation/CoreFoundation.h>
#include "camera_cepheus.h"
#ifdef HAKIOS_CEPHEUS_CAMERA
#include <CoreMedia/CMFormatDescription.h>
#include <dlfcn.h>
#endif
#ifdef HAKIOS_CEPHEUS_PROFILE
#include <IOKit/IOKitLib.h>
#include <QuartzCore/CATransform3D.h>
#include <dispatch/dispatch.h>
#endif
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { double x, y, w, h; } rect;

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static Class preview_class;

#ifdef HAKIOS_CEPHEUS_PROFILE
/* These are four-byte properties on RX2. Read back the live I/O registry
 * independently of Camera's choice. -1 means no ISP node, -2 an unknown type. */
static int
camera_capability(io_registry_entry_t isp, CFStringRef key)
{
	if (!isp) return -1;
	CFTypeRef value = IORegistryEntryCreateCFProperty(isp, key, NULL, 0);
	if (!value) return 0;
	int flag = -2;
	if (CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength(value) == sizeof(uint32_t)) {
		uint32_t n;
		CFDataGetBytes(value, CFRangeMake(0, sizeof(n)), (UInt8 *)&n);
		flag = n != 0;
	}
	CFRelease(value);
	return flag;
}

/* Observe CameraUI's stored preference separately from the graph it opens. */
static bool
report_camera_selection(void)
{
	CFBundleRef bundle = CFBundleGetMainBundle();
	CFStringRef identifier = bundle ? CFBundleGetIdentifier(bundle) : NULL;
	if (!identifier || !CFEqual(identifier, CFSTR("com.apple.camera"))) {
		say("hakios: Camera: cepheus default skipped (no Camera bundle)\n");
		return false;
	}
	CFStringRef key = CFSTR("CAMUserPreferenceCaptureDevice");
	CFTypeRef old = CFPreferencesCopyAppValue(key, kCFPreferencesCurrentApplication);
	const char *type = !old ? "absent" : "other";
	int original = -1;
	if (old && CFGetTypeID(old) == CFNumberGetTypeID()) {
		type = "number";
		if (!CFNumberGetValue(old, kCFNumberIntType, &original)) original = -1;
	} else if (old && CFGetTypeID(old) == CFStringGetTypeID()) {
		type = "string";
		if (CFEqual(old, CFSTR("0"))) original = 0;
		if (CFEqual(old, CFSTR("1"))) original = 1;
		if (CFEqual(old, CFSTR("2"))) original = 2;
	}
	if (old) CFRelease(old);
	Boolean valid;
	CFIndex selected = CFPreferencesGetAppIntegerValue(key, kCFPreferencesCurrentApplication, &valid);
	say("hakios: Camera: cepheus CAMUserPreferenceCaptureDevice original=%d type=%s default=%ld\n",
	    original, type, valid ? (long)selected : -1L);
	io_registry_entry_t isp = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/arm-io/isp");
	int front = camera_capability(isp, CFSTR("camera-front"));
	int rear = camera_capability(isp, CFSTR("camera-rear"));
	say("hakios: Camera: cepheus registry camera-front=%d camera-rear=%d\n", front, rear);
	if (isp) IOObjectRelease(isp);
#ifdef HAKIOS_CEPHEUS_REAR
	return front == 1 && rear == 1;
#else
	return front == 1 && rear == 0;
#endif
}
#endif

static bool
usable(rect r)
{
	return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0 && r.h > 0;
}

static void (*original_set_bounds)(id, SEL, rect);
static void (*original_set_frame)(id, SEL, rect);

#ifdef HAKIOS_CEPHEUS_CAMERA
static id
get_object(id object, const char *name)
{
	SEL sel = sel_registerName(name);
	return object && class_respondsToSelector(object_getClass(object), sel)
	    ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

#ifdef HAKIOS_CEPHEUS_PROFILE
static bool camera_profile_active;
static unsigned launch_item_reads;

#ifdef HAKIOS_CEPHEUS_REAR
/* CameraUI 24B156 can switch individual cameras when there is no
 * synchronized Back Dual Wide Camera. Its zoomControlSupported getter
 * otherwise omits this case. Let the stock buttons and capture engine
 * change inputs. Never turn on CameraUI's simulated super-wide device. */
#ifdef HAKIOS_CEPHEUS_REAR_PAIR
static bool
connected_back_port(CFStringRef unique_id, const char *type_name)
{
	id cls = (id)objc_getClass("AVCaptureDevice");
	SEL by_id = sel_registerName("deviceWithUniqueID:");
	CFStringRef *type = dlsym(RTLD_DEFAULT, type_name);
	if (!type || !*type || !cls || !class_respondsToSelector(object_getClass(cls), by_id)) return false;
	id device = ((id (*)(id, SEL, id))objc_msgSend)(cls, by_id, (id)unique_id);
	CFStringRef actual = (CFStringRef)get_object(device, "deviceType");
	SEL position = sel_registerName("position"), connected = sel_registerName("isConnected");
	return actual && CFEqual(actual, *type) &&
	    class_respondsToSelector(object_getClass(device), position) &&
	    class_respondsToSelector(object_getClass(device), connected) &&
	    ((long (*)(id, SEL))objc_msgSend)(device, position) == 1 &&
	    ((bool (*)(id, SEL))objc_msgSend)(device, connected);
}
#endif

static bool
rear_capability(id self, SEL selector)
{
#ifdef HAKIOS_CEPHEUS_REAR_PAIR
	if (sel_isEqual(selector, sel_registerName("isBackSuperWideSupported")) ||
	    sel_isEqual(selector, sel_registerName("zoomControlSupported"))) {
		/* Query AVFoundation lazily, outside the dylib constructor. A
		 * front-only or diagnostic capture library has no such pair. */
		static dispatch_once_t once;
		static bool pair;
		dispatch_once(&once, ^{
			bool wide = connected_back_port(CFSTR(N104_WIDE_ID), "AVCaptureDeviceTypeBuiltInWideAngleCamera");
			bool ultra = connected_back_port(CFSTR(N104_ULTRA_ID), "AVCaptureDeviceTypeBuiltInUltraWideCamera");
			pair = wide && ultra;
			say("hakios: Camera: cepheus physical ports wide=%d ultra=%d lens_picker=%d\n", wide, ultra, pair);
		});
		return pair;
	}
#endif
	return false;
}

static void
install_rear_capabilities(void)
{
	Class cls = objc_getClass("CAMCaptureCapabilities");
	/* One physical input runs at a time. Spatial overcapture needs a
	 * second input and Live Photo adds a companion movie to a still.
	 * Keep ordinary Photo and user-selected Video on the active port. */
	const char *const names[] = { "isBackWideDualSupported", "isBackDualSupported", "isBackTripleCameraSupported",
	    "isBackTelephotoSupported", "isBackSuperWideSupported", "zoomControlSupported",
	    "isBackLivePhotoSupported", "isBackSpatialOverCaptureSupported" };
	Method methods[sizeof(names) / sizeof(names[0])];
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		methods[i] = cls ? class_getInstanceMethod(cls, sel_registerName(names[i])) : NULL;
		if (!methods[i] || strcmp(method_getTypeEncoding(methods[i]), "B16@0:8")) {
			say("hakios: Camera: cepheus stock lens capabilities unavailable (%s)\n", names[i]);
			return;
		}
	}
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (!class_addMethod(cls, sel_registerName(names[i]), (IMP)rear_capability, method_getTypeEncoding(methods[i])))
			method_setImplementation(methods[i], (IMP)rear_capability);
	}
	say("hakios: Camera: cepheus rear capabilities live_photo=0 spatial_overcapture=0\n");
}
#endif

#if defined(HAKIOS_CEPHEUS_FRONT_ONLY) || defined(HAKIOS_CEPHEUS_VIDEO)
/* 24B156 Camera.app declares one UIWindowScene with CameraUI.WindowSceneDelegate.
 * The front-only profile uses Take Selfie or the front version of Record
 * Video. For rear video keep the original device in Record Video. Rear
 * photo needs no override, so CameraUI chooses the device normally. */
static id (*original_shortcut)(id, SEL);
static char launch_item_key;
#ifdef HAKIOS_CEPHEUS_VIDEO
#define LAUNCH_ACTION "video"
#define LAUNCH_MODE 1
#else
#define LAUNCH_ACTION "selfie"
#define LAUNCH_MODE 0
#endif

static id
new_launch_item(void)
{
	CFArrayRef items = CFBundleGetValueForInfoDictionaryKey(CFBundleGetMainBundle(),
	    CFSTR("UIApplicationShortcutItems"));
	Class cls = objc_getClass("UIApplicationShortcutItem");
	SEL init = sel_registerName("initWithType:localizedTitle:localizedSubtitle:icon:userInfo:");
	if (!items || CFGetTypeID(items) != CFArrayGetTypeID() || !cls || !class_respondsToSelector(cls, init))
		return nil;
	for (CFIndex i = 0; i < CFArrayGetCount(items); i++) {
		CFDictionaryRef row = CFArrayGetValueAtIndex(items, i);
		if (!row || CFGetTypeID(row) != CFDictionaryGetTypeID()) continue;
		CFStringRef type = CFDictionaryGetValue(row, CFSTR("UIApplicationShortcutItemType"));
		if (!type || !CFEqual(type, CFSTR("com.apple.camera.shortcuts." LAUNCH_ACTION))) continue;
		CFStringRef title = CFDictionaryGetValue(row, CFSTR("UIApplicationShortcutItemTitle"));
		CFDictionaryRef info = CFDictionaryGetValue(row, CFSTR("UIApplicationShortcutItemUserInfo"));
		if (!title || CFGetTypeID(title) != CFStringGetTypeID() || !info ||
		    CFGetTypeID(info) != CFDictionaryGetTypeID()) return nil;
		CFNumberRef device = CFDictionaryGetValue(info, CFSTR("CAMCaptureDevice"));
		CFNumberRef mode = CFDictionaryGetValue(info, CFSTR("CAMCaptureMode"));
		int d, m;
		if (!device || !mode || CFGetTypeID(device) != CFNumberGetTypeID() ||
		    CFGetTypeID(mode) != CFNumberGetTypeID() || !CFNumberGetValue(device, kCFNumberIntType, &d) ||
		    !CFNumberGetValue(mode, kCFNumberIntType, &m) || m != LAUNCH_MODE) return nil;
#ifdef HAKIOS_CEPHEUS_VIDEO
		if (d != 0) return nil;
#ifdef HAKIOS_CEPHEUS_FRONT_ONLY
		const int front = 1;
		CFNumberRef camera = CFNumberCreate(NULL, kCFNumberIntType, &front);
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, info);
		if (!camera || !copy) {
			if (camera) CFRelease(camera);
			if (copy) CFRelease(copy);
			return nil;
		}
		CFDictionarySetValue(copy, CFSTR("CAMCaptureDevice"), camera);
		CFRelease(camera);
		info = copy;
#endif
#else
		if (d != 1) return nil;
#endif
		id item = ((id (*)(id, SEL, id, id, id, id, id))objc_msgSend)(get_object((id)cls, "alloc"), init,
		    (id)type, (id)title, nil, nil, (id)info);
#if defined(HAKIOS_CEPHEUS_VIDEO) && defined(HAKIOS_CEPHEUS_FRONT_ONLY)
		CFRelease(copy);
#endif
		return item;
	}
	return nil;
}

static id
scene_shortcut(id options, SEL selector)
{
	id item = original_shortcut(options, selector);
	if (item) return item;
	item = objc_getAssociatedObject(options, &launch_item_key);
	if (!item) {
		if (get_object(get_object(options, "URLContexts"), "anyObject") ||
		    get_object(get_object(options, "userActivities"), "anyObject") ||
		    get_object(options, "handoffUserActivityType") || get_object(options, "notificationResponse") ||
		    get_object(options, "cloudKitShareMetadata")) return nil;
		item = new_launch_item();
		if (!item) {
			say("hakios: Camera: cepheus stock " LAUNCH_ACTION " unavailable in Camera.app\n");
			return nil;
		}
		objc_setAssociatedObject(options, &launch_item_key, item, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		((void (*)(id, SEL))objc_msgSend)(item, sel_registerName("release"));
	}
	if (__atomic_fetch_add(&launch_item_reads, 1, __ATOMIC_RELAXED) == 0)
		say("hakios: Camera: cepheus scene shortcut=com.apple.camera.shortcuts." LAUNCH_ACTION
#ifdef HAKIOS_CEPHEUS_REAR
		    " device=0 mode=%d\n", LAUNCH_MODE);
#else
		    " device=1 mode=%d\n", LAUNCH_MODE);
#endif
	return item;
}

static void
install_camera_launch(void)
{
	Class cls = objc_getClass("UISceneConnectionOptions");
	SEL sel = sel_registerName("shortcutItem");
	Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
	if (!m || method_getNumberOfArguments(m) != 2 || method_getTypeEncoding(m)[0] != '@') {
		say("hakios: Camera: cepheus no scene shortcut getter\n");
		return;
	}
	original_shortcut = (typeof(original_shortcut))method_getImplementation(m);
	if (!class_addMethod(cls, sel, (IMP)scene_shortcut, method_getTypeEncoding(m)))
		method_setImplementation(m, (IMP)scene_shortcut);
	say("hakios: Camera: cepheus stock " LAUNCH_ACTION " available for ordinary scene connections\n");
}
#endif

static void fix_sublayers(id self);

static void
report_preview_layer(id layer, const char *role)
{
	rect b = ((rect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
	rect f = ((rect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("frame"));
	CGPoint p = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("position"));
	CGAffineTransform t = ((CGAffineTransform (*)(id, SEL))objc_msgSend)(layer, sel_registerName("affineTransform"));
	say("hakios: Camera: cepheus %s %s bounds=%g,%g %gx%g frame=%g,%g %gx%g position=%g,%g affine=%g,%g,%g,%g,%g,%g\n",
	    role, object_getClassName(layer), b.x, b.y, b.w, b.h, f.x, f.y, f.w, f.h, p.x, p.y,
	    t.a, t.b, t.c, t.d, t.tx, t.ty);
}

/* AVCaptureDevicePosition is 1 for both back ports and 2 for the front.
 * The same preview layer can survive a flip to a different camera. */
static long
preview_position(id layer)
{
	id port = get_object(get_object(get_object(layer, "connection"), "inputPorts"), "firstObject");
	SEL position = sel_registerName("sourceDevicePosition");
	return port && class_respondsToSelector(object_getClass(port), position)
	    ? ((long (*)(id, SEL))objc_msgSend)(port, position) : -1;
}

/* The connection getter has no completion callback. Sample the resulting
 * AVCaptureInputPort after launch without delaying or redirecting the app. */
static void
report_scene_camera(void *context)
{
	id layer = (id)context;
	say("hakios: Camera: cepheus scene shortcut_reads=%u preview_position=%ld\n",
	    __atomic_load_n(&launch_item_reads, __ATOMIC_RELAXED), preview_position(layer));
	report_preview_layer(layer, "preview-parent");
	id sub = get_object(get_object(layer, "sublayers"), "firstObject");
	if (sub) report_preview_layer(sub, "preview-picture");
	fix_sublayers(layer);
	((void (*)(id, SEL))objc_msgSend)(layer, sel_registerName("release"));
}

/* The input port can acquire or change its format without a layout pass.
 * NSNotificationCenter's selector observers are weak on this iOS version. */
static SEL format_changed;
static char observing_format;

static void
relayout_preview(void *context)
{
	id layer = (id)context;
	fix_sublayers(layer);
	((void (*)(id, SEL))objc_msgSend)(layer, sel_registerName("release"));
}

static void
port_format_changed(id layer, SEL selector, id notification)
{
	dispatch_async_f(dispatch_get_main_queue(), (void *)get_object(layer, "retain"), relayout_preview);
}

static void
observe_preview_format(id layer)
{
	if (!format_changed || objc_getAssociatedObject(layer, &observing_format)) return;
	id *name = dlsym(RTLD_DEFAULT, "AVCaptureInputPortFormatDescriptionDidChangeNotification");
	id center = get_object((id)objc_getClass("NSNotificationCenter"), "defaultCenter");
	if (!name || !*name || !center) return;
	objc_setAssociatedObject(layer, &observing_format, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	((void (*)(id, SEL, id, SEL, id, id))objc_msgSend)(center,
	    sel_registerName("addObserver:selector:name:object:"), layer, format_changed, *name, nil);
}

/* Select CameraUI's Most Compatible encoding for the Mi 9 cameras.
 * The 24B156 getters are BOOL. Leave the actual choice of supported codec
 * to CameraUI and AVFoundation, and leave the user's saved settings alone. */
static bool
video_encoding_preference(id self, SEL selector)
{
	static unsigned seen;
	bool compatible = sel_isEqual(selector, sel_registerName("usingMostCompatibleEncoding"));
	unsigned bit = compatible ? 1u : 2u;
	if (!(__atomic_fetch_or(&seen, bit, __ATOMIC_RELAXED) & bit))
		say("hakios: Camera: cepheus video %s=%d\n", sel_getName(selector), compatible);
	return compatible;
}

/* CameraUI 24B156 maps CAMUserPreferences.videoConfiguration (NSInteger)
 * to 6 = 720p30, 7 = 1080p30. N104's cameras support both on the
 * same Video-FullSensor-FES-30 stream. Only override the in-process getter. */
static long
video_configuration(id self, SEL selector)
{
	enum { video_720p30 = 6 };
	static bool seen;
	if (!__atomic_exchange_n(&seen, true, __ATOMIC_RELAXED))
		say("hakios: Camera: cepheus video %s=%d (720p30)\n", sel_getName(selector), video_720p30);
	return video_720p30;
}

static void
install_video_encoding(void)
{
	Class cls = objc_getClass("CAMUserPreferences");
	SEL selectors[] = { sel_registerName("usingMostCompatibleEncoding"),
	    sel_registerName("_preferHEVCWhenAvailable") };
	Method methods[2];
	for (int i = 0; i < 2; i++) {
		methods[i] = cls ? class_getInstanceMethod(cls, selectors[i]) : NULL;
		if (!methods[i] || strcmp(method_getTypeEncoding(methods[i]), "B16@0:8")) {
			say("hakios: Camera: cepheus video encoding preference unavailable (%s)\n",
			    sel_getName(selectors[i]));
			return;
		}
	}
	for (int i = 0; i < 2; i++)
		if (!class_addMethod(cls, selectors[i], (IMP)video_encoding_preference,
		    method_getTypeEncoding(methods[i])))
			method_setImplementation(methods[i], (IMP)video_encoding_preference);
	say("hakios: Camera: cepheus video Most Compatible requested\n");

	SEL configuration = sel_registerName("videoConfiguration");
	Method m = class_getInstanceMethod(cls, configuration);
	if (!m || strcmp(method_getTypeEncoding(m), "q16@0:8")) {
		say("hakios: Camera: cepheus video configuration unavailable, keeping stock resolution\n");
		return;
	}
	if (!class_addMethod(cls, configuration, (IMP)video_configuration, method_getTypeEncoding(m)))
		method_setImplementation(m, (IMP)video_configuration);
}
#endif

/* N104's 414x896 container shows Photo at y=134 (414x552) or Video at
 * y=62 (414x736). Use the launch mode only until the port has a format. */
static char repaired_picture;
static char adjusting_picture;
static typeof(&CMVideoFormatDescriptionGetPresentationDimensions) presentation_dimensions;

static rect
picture_frame(rect bounds, CGSize source, double origin_y)
{
#ifdef HAKIOS_CEPHEUS_VIDEO
	double ratio = 16.0 / 9.0;
#else
	double ratio = 4.0 / 3.0;
#endif
	if (source.width > 0 && source.height > 0 && isfinite(source.width) && isfinite(source.height))
		ratio = fmax(source.width, source.height) / fmin(source.width, source.height);
	if (fabs(ratio - 4.0 / 3.0) < .01) ratio = 4.0 / 3.0;
	if (fabs(ratio - 16.0 / 9.0) < .01) ratio = 16.0 / 9.0;
	double aspect = bounds.w > bounds.h ? ratio : 1 / ratio;
	double w = fmin(bounds.w, bounds.h * aspect), h = w / aspect;
	double y = (bounds.h - h) / 2;

	if (fabs(bounds.w - 414) < 0.5 && fabs(bounds.h - 896) < 0.5 &&
	    isfinite(origin_y) && fabs(origin_y) <= 38) {
		if (ratio == 4.0 / 3.0) y = 134 - origin_y;
		if (ratio == 16.0 / 9.0) y = 62 - origin_y;
	}
	return (rect){ bounds.x + (bounds.w - w) / 2, bounds.y + y, w, h };
}

static rect
preview_picture(id layer, rect bounds)
{
	static unsigned reported;
	id port = get_object(get_object(get_object(layer, "connection"), "inputPorts"), "firstObject");
	SEL sel = sel_registerName("formatDescription");
	CMFormatDescriptionRef format = port && class_respondsToSelector(object_getClass(port), sel)
	    ? ((CMFormatDescriptionRef (*)(id, SEL))objc_msgSend)(port, sel) : NULL;
	CGSize size = format && presentation_dimensions ? presentation_dimensions(format, true, true) : (CGSize){ 0, 0 };
	rect frame = ((rect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("frame"));
	rect picture = picture_frame(bounds, size, frame.y);

	unsigned bit = !size.width || !size.height ? 1u :
	    (fmax(size.width, size.height) > 1.5 * fmin(size.width, size.height) ? 2u : 4u);
	if (!(__atomic_fetch_or(&reported, bit, __ATOMIC_RELAXED) & bit)) {
		say("hakios: Camera: cepheus preview %gx%g y=%g port=%gx%g picture=%g,%g %gx%g\n",
		    bounds.w, bounds.h, frame.y, size.width, size.height, picture.x, picture.y, picture.w, picture.h);
	}
	return picture;
}
#endif

static bool
is_preview(id layer)
{
	for (Class c = object_getClass(layer); c != Nil; c = class_getSuperclass(c)) {
		if (c == preview_class) {
			return true;
		}
	}
	return false;
}

static bool
fix(id self, rect *r, const char *what)
{
	static int told;
	id super;
	rect bounds;

	if (usable(*r) || preview_class == Nil) {
		return false;
	}
	super = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("superlayer"));
	if (super == nil || !is_preview(super)) {
		return false;
	}
	bounds = ((rect (*)(id, SEL))objc_msgSend)(super, sel_registerName("bounds"));
	if (!usable(bounds)) {
		return false;
	}
#ifdef HAKIOS_CEPHEUS_CAMERA
	objc_setAssociatedObject(self, &repaired_picture, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	bounds = preview_picture(super, bounds);
	if (!strcmp(what, "bounds")) {
		bounds.x = bounds.y = 0;
	}
#endif
	if (!told) {
		told = 1;
		say("hakios: Camera: the preview's picture layer was given %s %g,%g %gx%g: the preview layer's %gx%g instead\n", what,
		    r->x, r->y, r->w, r->h, bounds.w, bounds.h);
	}
	*r = bounds;
	return true;
}

static void
set_bounds(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "bounds");
	original_set_bounds(self, sel, r);
}

static void
set_frame(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "frame");
	original_set_frame(self, sel, r);
}

/*
 * And where AVFoundation gives the sublayer no size at all (it stays at its first, 0x0), at the preview layer's
 * layout: each sublayer without a usable size gets the preview layer's bounds, centred.
 */
typedef void (*layout_fn)(id, SEL);
static layout_fn original_layouts[2];
static Class layout_classes[2];

#ifdef HAKIOS_CEPHEUS_PROFILE
/* The remote image queue draws a full 1080x2340 surface even when its
 * CALayer has 414x736 bounds. Scale its contents about the aperture centre,
 * leaving the preview frame and CameraUI controls in their own coordinates. */
static void
fit_queue(id layer, rect bounds, rect picture)
{
	static char fitted;
	CATransform3D current = ((CATransform3D (*)(id, SEL))objc_msgSend)(layer, sel_registerName("sublayerTransform"));
	CATransform3D identity = { .m11 = 1, .m22 = 1, .m33 = 1, .m44 = 1 };
	CATransform3D target = identity;
	bool ours = objc_getAssociatedObject(layer, &fitted) != nil;
	if (!ours && memcmp(&current, &identity, sizeof(identity))) return;
	CGPoint anchor = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("anchorPoint"));
	/* Reflect only the image queue about the viewfinder centre. The
	 * encoder and CameraUI controls do not pass through this layer. */
	bool mirror = camera_profile_active;
#ifdef HAKIOS_CEPHEUS_REAR
	mirror = mirror && preview_position(layer) == 2;
#endif
	if (mirror) {
		double centre = picture.x + picture.w / 2;
		target.m11 = -1;
		target.m41 = 2 * (centre - bounds.x - anchor.x * bounds.w);
	}
	if (fabs(bounds.w - 414) < .5 && fabs(bounds.h - 896) < .5 &&
	    (fabs(picture.h - 736) < .5 || fabs(picture.h - 552) < .5)) {
		double centre = picture.y + picture.h / 2;
		target.m22 = (picture.h / picture.w) * (1080.0 / 2340.0);
		target.m42 = (centre - bounds.y - anchor.y * bounds.h) * (1 - target.m22);
	}
	if (fabs(current.m11 - target.m11) < .00001 && fabs(current.m41 - target.m41) < .001 &&
	    fabs(current.m22 - target.m22) < .00001 && fabs(current.m42 - target.m42) < .001) return;
	objc_setAssociatedObject(layer, &adjusting_picture, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	objc_setAssociatedObject(layer, &fitted, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	((void (*)(id, SEL, CATransform3D))objc_msgSend)(layer, sel_registerName("setSublayerTransform:"), target);
	objc_setAssociatedObject(layer, &adjusting_picture, nil, OBJC_ASSOCIATION_ASSIGN);
	say("hakios: Camera: cepheus queue scaleY=%g translationY=%g scaleX=%g translationX=%g\n",
	    target.m22, target.m42, target.m11, target.m41);
}
#endif

static void
fix_sublayers(id self)
{
	static int told;
	rect bounds = ((rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	id sublayers = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sublayers"));
	long count = sublayers != nil ? ((long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;

	if (!usable(bounds)) {
		return;
	}
#ifdef HAKIOS_CEPHEUS_CAMERA
	if (objc_getAssociatedObject(self, &adjusting_picture)) return;
#endif
#ifdef HAKIOS_CEPHEUS_PROFILE
	static bool observed;
	if (camera_profile_active && count > 0) observe_preview_format(self);
	if (camera_profile_active && !observed && count > 0) {
		observed = true;
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 6LL * NSEC_PER_SEC), dispatch_get_main_queue(),
		    (void *)get_object(self, "retain"), report_scene_camera);
	}
#endif
	for (long i = 0; i < count; i++) {
		id sub = ((id (*)(id, SEL, long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), i);
		rect b = ((rect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
		rect picture = bounds;

#ifdef HAKIOS_CEPHEUS_CAMERA
		/* AVFoundation can give its sole picture layer the entire N104
		 * container. Leave other sized layers under CameraUI's control. */
		if (!objc_getAssociatedObject(sub, &repaired_picture)) {
			bool fullscreen = count == 1 && fabs(bounds.w - 414) < .5 && fabs(bounds.h - 896) < .5 &&
			    fabs(b.w - bounds.w) < .5 && fabs(b.h - bounds.h) < .5;
			if (usable(b) && !fullscreen) continue;
			objc_setAssociatedObject(sub, &repaired_picture, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
		}
		picture = preview_picture(self, bounds);
#ifdef HAKIOS_CEPHEUS_PROFILE
		if (count == 1) fit_queue(self, bounds, picture);
#endif
#else
		if (usable(b)) continue;
#endif
		struct { double x, y; } centre = { picture.x + picture.w / 2, picture.y + picture.h / 2 };
#ifdef HAKIOS_CEPHEUS_CAMERA
		CGPoint p = ((CGPoint (*)(id, SEL))objc_msgSend)(sub, sel_registerName("position"));
		if (usable(b) && fabs(b.w - picture.w) < .01 && fabs(b.h - picture.h) < .01 &&
		    fabs(p.x - centre.x) < .01 && fabs(p.y - centre.y) < .01) continue;
		objc_setAssociatedObject(self, &adjusting_picture, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
#endif
		if (told < 3) {
			told++;
			say("hakios: Camera: the preview's sublayer %s had bounds %g,%g %gx%g at layout: setting %gx%g\n",
			    object_getClassName(sub), b.x, b.y, b.w, b.h, picture.w, picture.h);
		}
		original_set_bounds(sub, sel_registerName("setBounds:"), (rect){ 0, 0, picture.w, picture.h });
		((void (*)(id, SEL, typeof(centre)))objc_msgSend)(sub, sel_registerName("setPosition:"), centre);
#ifdef HAKIOS_CEPHEUS_CAMERA
		objc_setAssociatedObject(self, &adjusting_picture, nil, OBJC_ASSOCIATION_ASSIGN);
#endif
#ifdef HAKIOS_CEPHEUS_PROFILE
		static unsigned reports;
		if (reports++ < 10) report_preview_layer(sub, "preview-layout");
#endif
	}
}

static void
layout_0(id self, SEL sel)
{
	original_layouts[0](self, sel);
	fix_sublayers(self);
}

static void
layout_1(id self, SEL sel)
{
	original_layouts[1](self, sel);
	fix_sublayers(self);
}

typedef void (*add_fn)(id, SEL, id);
typedef void (*insert_fn)(id, SEL, id, unsigned);
static add_fn original_add;
static insert_fn original_insert;

static void
add_sublayer(id self, SEL sel, id layer)
{
	original_add(self, sel, layer);
	fix_sublayers(self);
}

static void
insert_sublayer(id self, SEL sel, id layer, unsigned index)
{
	original_insert(self, sel, layer, index);
	fix_sublayers(self);
}

static void
hook_layout(void)
{
	static const char *const names[2] = { "AVCaptureVideoPreviewLayer", "AVSpatialOverCaptureVideoPreviewLayer" };
	static const IMP with[2] = { (IMP)layout_0, (IMP)layout_1 };
	SEL layout = sel_registerName("layoutSublayers");
#ifdef HAKIOS_CEPHEUS_CAMERA
	presentation_dimensions = dlsym(RTLD_DEFAULT, "CMVideoFormatDescriptionGetPresentationDimensions");
#endif
#ifdef HAKIOS_CEPHEUS_PROFILE
	SEL changed = sel_registerName("hakiosPreviewPortFormatDidChange:");
	if (class_addMethod(preview_class, changed, (IMP)port_format_changed, "v24@0:8@16"))
		format_changed = changed;
#endif

	for (int i = 0; i < 2; i++) {
		Class c = objc_getClass(names[i]);
		Method m = c != Nil ? class_getInstanceMethod(c, layout) : NULL;

		if (m == NULL) {
			continue;
		}
		/* (a method of its own, or one it inherits: the latter is added to the class, not replaced in CALayer) */
		if (class_addMethod(c, layout, with[i], method_getTypeEncoding(m))) {
			original_layouts[i] = (layout_fn)method_getImplementation(m);
		} else {
			original_layouts[i] = (layout_fn)method_setImplementation(m, with[i]);
		}
		layout_classes[i] = c;
	}
	{
		Class c = objc_getClass("AVCaptureVideoPreviewLayer");
		SEL add = sel_registerName("addSublayer:"), insert = sel_registerName("insertSublayer:atIndex:");
		Method a = c != Nil ? class_getInstanceMethod(c, add) : NULL, n = c != Nil ? class_getInstanceMethod(c, insert) : NULL;

		if (a != NULL) {
			original_add = (add_fn)method_getImplementation(a);
			if (!class_addMethod(c, add, (IMP)add_sublayer, method_getTypeEncoding(a))) {
				original_add = (add_fn)method_setImplementation(a, (IMP)add_sublayer);
			}
		}
		if (n != NULL) {
			original_insert = (insert_fn)method_getImplementation(n);
			if (!class_addMethod(c, insert, (IMP)insert_sublayer, method_getTypeEncoding(n))) {
				original_insert = (insert_fn)method_setImplementation(n, (IMP)insert_sublayer);
			}
		}
	}
}

__attribute__((constructor))
static void
camera_app_init(void)
{
	const char *name = getprogname();
	Class layer = objc_getClass("CALayer");
	Method bounds, frame;

	if (name == NULL || strcmp(name, "Camera") != 0 || layer == Nil) {
		return;
	}
#ifdef HAKIOS_CEPHEUS_PROFILE
	camera_profile_active = report_camera_selection();
	if (camera_profile_active) {
#ifdef HAKIOS_CEPHEUS_REAR
		install_rear_capabilities();
#endif
#if defined(HAKIOS_CEPHEUS_FRONT_ONLY) || defined(HAKIOS_CEPHEUS_VIDEO)
		install_camera_launch();
#endif
		install_video_encoding();
	}
#endif
	preview_class = objc_getClass("AVCaptureVideoPreviewLayer");
	bounds = class_getInstanceMethod(layer, sel_registerName("setBounds:"));
	frame = class_getInstanceMethod(layer, sel_registerName("setFrame:"));
	if (preview_class == Nil || bounds == NULL || frame == NULL) {
		say("hakios: Camera: no AVCaptureVideoPreviewLayer or CALayer setters here: the preview is left alone\n");
		return;
	}
	original_set_bounds = (void (*)(id, SEL, rect))method_setImplementation(bounds, (IMP)set_bounds);
	original_set_frame = (void (*)(id, SEL, rect))method_setImplementation(frame, (IMP)set_frame);
	hook_layout();
	say("hakios: Camera: a sublayer of the preview layer without a size takes the preview's\n");
}
