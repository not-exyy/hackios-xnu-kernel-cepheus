/* macOS Foundation fixture for the SpringBoard widget retry path. */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <assert.h>
#include <pthread.h>
#include <time.h>

static const char *boot_arguments;
static unsigned installs, calls, teardowns, logs;
static id delivered;
static uint64_t now_ns = NSEC_PER_SEC;
static uintptr_t slide;
static bool supported = true;
static void (*callback)(id, SEL, id, id);

@interface FBScene : NSObject
@property bool isValid, isActive, isForeground;
@end
@implementation FBScene
- (id)settings { return self; }
@end

@interface Transition : NSObject
@property (assign) NSError *error;
@end
@implementation Transition
@end

@interface CHUISWidgetHostViewController : NSObject
@property (assign) FBScene *scene;
@property bool invalidated;
@property (assign) Transition *reenter;
@end
@implementation CHUISWidgetHostViewController
- (id)_scene { return self.scene; }
- (void)_tearDownScene
{
	assert(self.scene && !self.scene.isActive);
	teardowns++;
	if (self.reenter) {
		/* Even a synchronous notification before clearing _scene must not
		 * reactivate the scene or recursively tear it down. */
		id context = self.reenter;
		self.reenter = nil;
		callback(self, sel_registerName("sceneDidDeactivate:withContext:"), self.scene, context);
	}
	self.scene = nil;
}
@end

@interface OtherHost : CHUISWidgetHostViewController
@end
@implementation OtherHost
- (void)_tearDownScene { assert(false); }
@end

static void
stock(id host, SEL cmd, id scene, id context)
{
	assert(host && scene && sel_isEqual(cmd, sel_registerName("sceneDidDeactivate:withContext:")));
	delivered = context;
	calls++;
}

static bool
replace_method(const char *cls, const char *method, uintptr_t imp, IMP hook, IMP *previous)
{
	assert(!strcmp(cls, "CHUISWidgetHostViewController") && !strcmp(method, "sceneDidDeactivate:withContext:"));
	assert(imp == 0x203a7e1e4UL);
	*previous = (IMP)stock;
	callback = (void (*)(id, SEL, id, id))hook;
	installs++;
	return true;
}

#define SEND(type, obj, name) ((type (*)(id, SEL))objc_msgSend)((id)(obj), sel_registerName(name))
#define SEND1(type, obj, name, argtype, arg) ((type (*)(id, SEL, argtype))objc_msgSend)((id)(obj), sel_registerName(name), arg)
#define sysctlbyname(key, out, length, value, len) (strlcpy(out, boot_arguments, *(length)), 0)
#define port_method_abi(cls, name, type) supported
static void cepheus_zoom_log(const char *format, ...) { assert(format); logs++; }
#define clock_gettime_nsec_np(clock) now_ns
#include "../userland/userland/src/cepheus_widget_retry.h"

static void
notify(CHUISWidgetHostViewController *host, Transition *context)
{
	callback(host, sel_registerName("sceneDidDeactivate:withContext:"), host.scene, context);
}

static FBScene *
fresh_scene(void)
{
	FBScene *scene = [[FBScene new] autorelease];
	scene.isForeground = scene.isValid = true;
	return scene;
}

int
main(void)
{
	@autoreleasepool {
		boot_arguments = "sb_widget_retry=1 other_sb_widget_teardown=1 sb_widget_teardown=10 sb_widget_teardown=0";
		cepheus_widget_retry_install();
		assert(!installs && !logs);
		boot_arguments = "test=1 sb_widget_teardown=1 other=1";
		cepheus_widget_retry_install(); /* wrong IMP */
		assert(!installs);
		slide = (uintptr_t)class_getMethodImplementation([CHUISWidgetHostViewController class],
		    @selector(_tearDownScene)) - 0x203a7e0c4UL;
		supported = false;
		cepheus_widget_retry_install();
		assert(!installs);
		supported = true;
		cepheus_widget_retry_install();
		assert(installs == 1);
		logs = 0;

		CHUISWidgetHostViewController *host = [[CHUISWidgetHostViewController new] autorelease];
		host.scene = fresh_scene();
		Transition *a = [[Transition new] autorelease];
		NSDictionary *info = @{ NSLocalizedFailureReasonErrorKey: @"Scene activation failed." };
		NSError *failure = [NSError errorWithDomain:@"FBSceneErrorDomain" code:1 userInfo:info];
		for (NSError *other in @[
		    [NSError errorWithDomain:@"Other" code:1 userInfo:info],
		    [NSError errorWithDomain:@"FBSceneErrorDomain" code:2 userInfo:info],
		    [NSError errorWithDomain:@"FBSceneErrorDomain" code:1 userInfo:nil]]) {
			a.error = other;
			notify(host, a);
			notify(host, a);
		}
		assert(calls == 6 && !teardowns);
		a.error = failure;
		calls = 0;
		notify(host, a);
		assert(calls == 1 && delivered == a && logs == 1);
		now_ns += 1501 * NSEC_PER_MSEC;
		notify(host, a);
		assert(calls == 2 && !teardowns);
		now_ns += 950 * NSEC_PER_MSEC;
		host.reenter = a;
		notify(host, a);
		assert(calls == 2 && !host.scene && teardowns == 1 && !host.reenter);

		for (int change = 0; change < 6; change++) {
			calls = 0;
			host.invalidated = false;
			host.scene = fresh_scene();
			FBScene *old = host.scene;
			a.error = failure;
			notify(host, a);
			switch (change) {
			case 0: old.isActive = true; break;
			case 1: old.isValid = false; break;
			case 2: old.isForeground = false; break;
			case 3: host.scene = fresh_scene(); break;
			case 4: a.error = nil; break;
			case 5: host.invalidated = true; break;
			}
			callback(host, sel_registerName("sceneDidDeactivate:withContext:"), old, a);
			assert(calls == 2 && teardowns == 1);
		}
		host.invalidated = false;
		OtherHost *other = [[OtherHost new] autorelease];
		other.scene = host.scene;
		notify(other, a);
		notify(other, a);
		assert(calls == 4 && teardowns == 1);
		notify(host, a);
		notify(host, nil);
		notify(host, a);
		assert(calls == 7 && teardowns == 1);
		for (unsigned i = 0; i < 10; i++) {
			host.scene = fresh_scene();
			notify(host, a);
			assert(host.scene);
			notify(host, a);
			assert(!host.scene && teardowns == i + 2);
		}
		assert(logs == 12);
	}
	puts("cepheus_widget_retry: PASS (synchronous teardown)");
	return 0;
}
