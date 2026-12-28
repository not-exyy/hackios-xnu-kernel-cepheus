/*
 * SpringBoard 24B156. The app overlay builds its status bar on the main thread.
 * At 0x227969e08 the native recycler consults the limit before choosing between
 * discarding the view and resetting it, hiding it and returning it to its pool.
 * sb_pool=trace measures those paths. sb_pool=1 permits one slot if that limit
 * was zero, only during removal of the app overlay on the internal screen.
 * All view management, callbacks and style selection remain in SpringBoard.
 */
#include <pthread.h>
#include <time.h>

static void (*status_create_original)(id, SEL);
static void (*status_remove_original)(id, SEL);
static void (*status_recycle_original)(id, SEL, id);
static id (*status_get_original)(id, SEL, id, CGRect);
static unsigned long (*status_limit_original)(id, SEL);
static bool status_one_slot;

/* Main-thread only. Neither the app controller nor the recycled views are held. */
static bool status_in_create, status_in_remove;
static id status_recycling;
static unsigned status_reports, status_next;
static struct status_sample {
	id pool, view; /* stable zeroing weak slots */
} status_history[16];

static bool
status_internal(id pool)
{
	if (object_getClass(pool) != objc_getClass("SBStatusBarReusePool")) return false;
	id scene = SEND(id, pool, "windowScene");
	if (!SEND1(bool, scene, "isKindOfClass:", Class, objc_getClass("UIWindowScene"))) return false;
	id screen = SEND(id, scene, "screen");
	if (!screen || screen != SEND(id, objc_getClass("UIScreen"), "mainScreen")) return false;
	id config = SEND(id, screen, "displayConfiguration");
	return SEND1(bool, config, "isKindOfClass:", Class, objc_getClass("FBSDisplayConfiguration")) &&
	    !SEND(bool, config, "isExternal");
}

static unsigned long
status_limit(id pool, SEL cmd)
{
	unsigned long original = status_limit_original(pool, cmd);
	if (!pthread_main_np() || status_recycling != pool) return original;
	bool internal = status_internal(pool);
	unsigned long limit = original;
	if (status_one_slot && original == 0 && internal && status_in_remove) limit = 1;
	if (status_reports < 96) {
		status_reports++;
		cepheus_zoom_log("hakios: status pool: limit=%lu out=%lu internal=%d app=%d\n",
		    original, limit, internal, status_in_remove);
	}
	return limit;
}

static void
status_recycle(id pool, SEL cmd, id view)
{
	if (!pthread_main_np() || !view || status_recycling) {
		status_recycle_original(pool, cmd, view);
		return;
	}
	/* A weak observation cannot keep a discarded view alive or match another
	 * object that later occupies its old address. No access to pool storage. */
	struct status_sample *sample = &status_history[status_next++ % 16];
	objc_storeWeak(&sample->pool, pool);
	objc_storeWeak(&sample->view, view);
	status_recycling = pool;
	status_recycle_original(pool, cmd, view);
	status_recycling = nil;
	if (status_reports < 96) {
		status_reports++;
		cepheus_zoom_log("hakios: status pool: recycle app=%d\n", status_in_remove);
	}
}

static id
status_get(id pool, SEL cmd, id reason, CGRect frame)
{
	id result = status_get_original(pool, cmd, reason, frame);
	if (!pthread_main_np() || !result) return result;
	bool hit = false;
	for (unsigned i = 0; i < 16; i++) {
		struct status_sample *sample = &status_history[i];
		if (objc_loadWeak(&sample->pool) == pool && objc_loadWeak(&sample->view) == result) {
			hit = true;
			objc_storeWeak(&sample->view, nil);
			objc_storeWeak(&sample->pool, nil);
		}
	}
	if (status_reports < 96) {
		status_reports++;
		cepheus_zoom_log("hakios: status pool: get app=%d reused=%d\n", status_in_create, hit);
	}
	return result;
}

static void
status_create(id owner, SEL cmd)
{
	if (!pthread_main_np() || status_in_create) {
		status_create_original(owner, cmd);
		return;
	}
	status_in_create = true;
	uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	status_create_original(owner, cmd);
	status_in_create = false;
	if (status_reports < 96) {
		status_reports++;
		cepheus_zoom_log("hakios: status pool: create at=%llu took=%llu us\n",
		    (unsigned long long)(start / 1000),
		    (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000));
	}
}

static void
status_remove(id owner, SEL cmd)
{
	if (!pthread_main_np() || status_in_remove) {
		status_remove_original(owner, cmd);
		return;
	}
	status_in_remove = true;
	status_remove_original(owner, cmd);
	status_in_remove = false;
}

static void
cepheus_status_reuse_install(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) return;
	char *rest = args, *word;
	bool wanted = false, change = false;
	while ((word = strsep(&rest, " \t")) != NULL) {
		if (strncmp(word, "sb_pool=", 8)) continue;
		if (wanted || (strcmp(word, "sb_pool=trace") && strcmp(word, "sb_pool=1"))) return;
		wanted = true;
		change = !strcmp(word, "sb_pool=1");
	}
	if (!wanted) return;
	const char *pool = "SBStatusBarReusePool", *app = "SBDeviceApplicationSceneViewController";
	Class screen = objc_getClass("UIScreen");
	Method main = screen ? class_getClassMethod(screen, sel_registerName("mainScreen")) : NULL;
	const char *type = main ? method_getTypeEncoding(main) : NULL;
	bool ready = type && !strcmp(type, "@16@0:8") &&
	    port_method_abi(pool, "windowScene", "@16@0:8") &&
	    port_method_abi("UIWindowScene", "screen", "@16@0:8") &&
	    port_method_abi("UIScreen", "displayConfiguration", "@16@0:8") &&
	    port_method_abi("FBSDisplayConfiguration", "isExternal", "B16@0:8") &&
	    port_method_abi(pool, "_resetStatusBar:clearOverrides:", "v28@0:8@16B24") &&
	    (uintptr_t)class_getMethodImplementation(objc_getClass(pool),
	        sel_registerName("_resetStatusBar:clearOverrides:")) == slide + 0x22716216cUL &&
	    port_method_abi(pool, "getReusableStatusBarWithReason:withFrame:", "@56@0:8@16{CGRect={CGPoint=dd}{CGSize=dd}}24") &&
	    port_method_abi(pool, "recycleStatusBar:", "v24@0:8@16") &&
	    port_method_abi(pool, "_statusBarInstanceLimit", "Q16@0:8") &&
	    port_method_abi(app, "_createStatusBar", "v16@0:8") &&
	    port_method_abi(app, "_removeStatusBar", "v16@0:8");
	/* Install the only policy change last. Each replace_method checks its IMP. */
	bool ok = ready &&
	    replace_method(app, "_createStatusBar", 0x2270fd7ccUL, (IMP)status_create, (IMP *)&status_create_original) &&
	    replace_method(app, "_removeStatusBar", 0x2271cb3e0UL, (IMP)status_remove, (IMP *)&status_remove_original) &&
	    replace_method(pool, "getReusableStatusBarWithReason:withFrame:", 0x2270f3cccUL, (IMP)status_get,
	        (IMP *)&status_get_original) &&
	    replace_method(pool, "recycleStatusBar:", 0x227969db4UL, (IMP)status_recycle, (IMP *)&status_recycle_original) &&
	    replace_method(pool, "_statusBarInstanceLimit", 0x227969eecUL, (IMP)status_limit, (IMP *)&status_limit_original);
	status_one_slot = ok && change;
	cepheus_zoom_log("hakios: status pool: installed=%d one=%d\n", ok, status_one_slot);
}
