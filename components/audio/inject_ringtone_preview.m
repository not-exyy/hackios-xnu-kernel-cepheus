/*
 * Preferences only, 24B156. TKTonePickerController sets forPreview=YES,
 * shouldRepeat=NO and keeps the TLAlert it stops on a new tap or dismissal.
 * The queue player opens these files but delivers no frames on cepheus.
 * Choose ToneLibrary's other local controller at the point where it saves
 * the backend on TLAlertContext, so stop and completion use that same route.
 * Leave the identifier, file, volume, ringer policy and sound lifetime alone.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <unistd.h>

@protocol PreviewConfiguration
- (BOOL)isForPreview;
- (BOOL)shouldRepeat;
- (long long)targetDevice;
- (NSURL *)externalToneFileURL;
- (unsigned long long)externalToneMediaLibraryItemIdentifier;
@end

@protocol PreviewAlert
- (id<PreviewConfiguration>)configuration;
- (NSString *)toneIdentifier;
- (long long)type;
@end

@protocol PreviewToneManager
+ (id<PreviewToneManager>)sharedToneManager;
- (NSString *)filePathForToneIdentifier:(NSString *)identifier;
@end

@protocol PreviewSystemSound
+ (instancetype)alloc;
- (instancetype)initWithSoundFileURL:(NSURL *)url soundID:(uint32_t)identifier requiresLongFormPlayback:(BOOL)longForm;
- (BOOL)isValid;
@end

/* -[TLAlertController _controllerForPlaybackBackEnd:] at 0x1d2374344 */
enum { QueuePlayer = 0, SystemSound = 1 };
typedef long long (*Backend)(id, SEL, id<PreviewAlert>);
typedef id (*SoundForAlert)(id, SEL, id<PreviewAlert>, NSString *);
static Backend original_backend;
static SoundForAlert original_sound;
static Class<PreviewToneManager> manager_class;
static Class<PreviewSystemSound> sound_class;
static char long_preview_key;
static atomic_bool done, pending;
extern const void *_dyld_get_shared_cache_range(size_t *);

static void
report(const char *format, ...)
{
	char message[192], line[256];
	va_list ap;

	va_start(ap, format);
	vsnprintf(message, sizeof(message), format, ap);
	va_end(ap);
	snprintf(line, sizeof(line), "CEPHEUS_PREVIEW pid=%d %s\n", getpid(), message);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	write(fd < 0 ? STDERR_FILENO : fd, line, strlen(line));
	if (fd >= 0) {
		close(fd);
	}
}

/* The nine files longer than 30 s in the verified 24B156 overlay (afinfo).
 * Avoid parsing media on the alert controller's queue just to get a duration.
 */
static bool
long_preview(NSString *file)
{
	return [@[@"Arpeggio-EncoreInfinitum.m4r", @"Chirp-EncoreInfinitum.m4r", @"Dreamer-EncoreRemix.m4r",
	    @"Journey-EncoreInfinitum.m4r", @"Little Bird-EncoreRemix.m4r", @"Seedling-EncoreInfinitum.m4r",
	    @"Storytime-EncoreInfinitum.m4r", @"Surge-EncoreRemix.m4r", @"Unfold-EncoreInfinitum.m4r"] containsObject:file];
}

/* Use the long-form option ToneLibrary normally reserves for wake-up alarms.
 * The invalid ID requests creation from the URL. The controller owns and
 * disposes this sound just as it does for an external file. Leave alternate
 * (deemphasized) sounds and all other alerts with the original resolver.
 */
static id
sound_for_alert(id self, SEL selector, id<PreviewAlert> alert, NSString *alternate)
{
	NSString *path = objc_getAssociatedObject(alert, &long_preview_key);
	if (path && !alternate.length) {
		id<PreviewSystemSound> sound = [[sound_class alloc] initWithSoundFileURL:[NSURL fileURLWithPath:path]
		    soundID:UINT32_MAX requiresLongFormPlayback:YES];
		BOOL valid = [sound isValid];
		report("long-form valid=%d file=%s", valid, path.lastPathComponent.UTF8String);
		if (valid) {
			return sound;
		}
	}
	return original_sound(self, selector, alert, alternate);
}

static long long
preview_backend(id self, SEL selector, id<PreviewAlert> alert)
{
	long long backend = original_backend(self, selector, alert);

	if (backend != QueuePlayer) {
		return backend;
	}
	id<PreviewConfiguration> config = [alert configuration];
	if (![config isForPreview] || [config shouldRepeat] || [config targetDevice] != 0 ||
	    [config externalToneFileURL] != nil || [config externalToneMediaLibraryItemIdentifier] != 0) {
		return backend;
	}
	NSString *identifier = [alert toneIdentifier];
	long long type = [alert type];
	/* On 24B156 ToneLibrary resolves the default ringtone from this placeholder. */
	if (![identifier hasPrefix:@"system:"] && !(type == 1 && [identifier isEqualToString:@"<default>"])) {
		return backend;
	}
	NSString *path = [[manager_class sharedToneManager] filePathForToneIdentifier:identifier];
	if (![path.pathExtension isEqualToString:@"m4r"] ||
	    ![path.stringByDeletingLastPathComponent isEqualToString:@"/Library/Ringtones"]) {
		report("type=%lld keep=queue reason=outside-catalog", type);
		return backend;
	}
	if (original_sound && long_preview(path.lastPathComponent)) {
		objc_setAssociatedObject(alert, &long_preview_key, path, OBJC_ASSOCIATION_COPY);
	}
	report("type=%lld queue->system file=%s", type, path.lastPathComponent.UTF8String);
	return SystemSound;
}

static bool
matches(Class cls, const char *name, const char *expected)
{
	Method method = class_getInstanceMethod(cls, sel_registerName(name));
	const char *abi = method ? method_getTypeEncoding(method) : NULL;

	if (!abi || strcmp(abi, expected)) {
		report("unchanged selector=%s abi=%s", name, abi ?: "missing");
		return false;
	}
	return true;
}

static void
install(__unused void *context)
{
	atomic_store(&pending, false);
	Class controller = objc_lookUpClass("TLAlertController");
	if (!controller || atomic_exchange(&done, true)) {
		return;
	}
	Class alert = objc_lookUpClass("TLAlert");
	Class config = objc_lookUpClass("TLAlertConfiguration");
	manager_class = objc_lookUpClass("TLToneManager");
	const char *name = "_playbackBackEndForAlert:";
	if (!matches(object_getClass(controller), name, "q24@0:8@16") ||
	    !matches(alert, "configuration", "@16@0:8") || !matches(alert, "toneIdentifier", "@16@0:8") ||
	    !matches(alert, "type", "q16@0:8") || !matches(config, "isForPreview", "B16@0:8") ||
	    !matches(config, "shouldRepeat", "B16@0:8") || !matches(config, "targetDevice", "q16@0:8") ||
	    !matches(config, "externalToneFileURL", "@16@0:8") ||
	    !matches(config, "externalToneMediaLibraryItemIdentifier", "Q16@0:8") ||
	    !matches(object_getClass(manager_class), "sharedToneManager", "@16@0:8") ||
	    !matches(manager_class, "filePathForToneIdentifier:", "@24@0:8@16")) {
		return;
	}
	Method method = class_getClassMethod(controller, sel_registerName(name));
	IMP imp = method_getImplementation(method);
	size_t length = 0;
	uintptr_t base = (uintptr_t)_dyld_get_shared_cache_range(&length);
	/* Verify the exact implementation whose enum we use, after the cache slide. */
	if (!base || (uintptr_t)imp - base != 0x1d237409cUL - 0x180000000UL) {
		report("unchanged reason=unexpected-ToneLibrary");
		return;
	}
	Class resolver = objc_lookUpClass("TLAlertSystemSoundController");
	sound_class = objc_lookUpClass("TLSystemSound");
	const char *resolve = "_soundForAlert:toneIdentifierForDeemphasizingAlert:";
	if (matches(object_getClass(resolver), resolve, "@32@0:8@16@24") &&
	    matches(sound_class, "initWithSoundFileURL:soundID:requiresLongFormPlayback:", "@32@0:8@16I24B28") &&
	    matches(sound_class, "isValid", "B16@0:8")) {
		Method sound = class_getClassMethod(resolver, sel_registerName(resolve));
		IMP resolve_imp = method_getImplementation(sound);
		if ((uintptr_t)resolve_imp - base == 0x1d23635c8UL - 0x180000000UL) {
			original_sound = (SoundForAlert)resolve_imp;
			method_setImplementation(sound, (IMP)sound_for_alert);
		}
	}
	original_backend = (Backend)imp;
	method_setImplementation(method, (IMP)preview_backend);
	report("installed build=24B156 long-form=%d", original_sound != NULL);
}

/* objc calls this with its lock held. Look up late-loaded classes on main. */
static void
image_loaded(__unused const struct mach_header *header)
{
	if (!atomic_load(&done) && !atomic_exchange(&pending, true)) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, install);
	}
}

__attribute__((constructor)) static void
preview_init(void)
{
	const char *name = getprogname();
	if (name && !strcmp(name, "Preferences")) {
		report("waiting for ToneLibrary");
		objc_addLoadImageFunc(image_loaded);
		image_loaded(NULL);
	}
}
