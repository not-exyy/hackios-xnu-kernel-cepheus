/* Optional SpringBoard workaround for a missing widget renderer on 24B156.
 * The failed activation completion in FBScene (0x1c5d8ca0c) reports a generic
 * operation failure. Its specific failure reason distinguishes this case from
 * other scene errors. The foreground widget observer immediately tries again
 * (0x203a7e3c8), sometimes occupying the main queue for hundreds of ms.
 *
 * Never leave the inactive scene attached while waiting for a retry.
 * ensureContentWithTimeout:completion: sends actions to any non-nil scene,
 * and FrontBoard asserts _active. At 0x203a72a98 a nil scene instead takes
 * the stock "Missing scene" completion path. On a repeated failure use
 * Chrono's synchronous teardown, as it does for background deactivation.
 * It clears _scene and _sceneForeground. The next live presentation or
 * live window attachment calls _updateSceneToForeground:YES, which creates
 * a fresh scene (0x203a70948). Snapshot-only appearances need no new scene.
 */
#include <pthread.h>
#include <time.h>

struct cepheus_widget_retry {
	id host, scene; /* zeroing weak references, kept at stable addresses */
	uint64_t last_attempt_ns;
	bool tearing_down;
};

static struct cepheus_widget_retry widget_retries[16];
static void (*widget_deactivate_original)(id, SEL, id, id);
static IMP widget_teardown_imp;
static ptrdiff_t widget_invalidated_offset;

static bool
widget_activation_failure(id host, id scene, id context)
{
	if (!host || !scene || !context || ((const unsigned char *)host)[widget_invalidated_offset] ||
	    SEND(id, host, "_scene") != scene ||
	    !SEND1(bool, scene, "isKindOfClass:", Class, objc_getClass("FBScene")) ||
	    !class_respondsToSelector(object_getClass(context), sel_registerName("error"))) {
		return false;
	}
	id error = SEND(id, context, "error");
	if (!SEND1(bool, error, "isKindOfClass:", Class, objc_getClass("NSError")) ||
	    SEND(long, error, "code") != 1 ||
	    !SEND1(bool, CFSTR("FBSceneErrorDomain"), "isEqual:", id, SEND(id, error, "domain"))) {
		return false;
	}
	id reason = SEND1(id, SEND(id, error, "userInfo"), "objectForKey:", id, (id)kCFErrorLocalizedFailureReasonKey);
	if (!SEND1(bool, CFSTR("Scene activation failed."), "isEqual:", id, reason)) {
		return false;
	}
	/* Activation failure passes NO to _deactivateAndInvalidate:transitionContext:
	 * (0x1c5d8ca34). Non-legacy scenes remain valid. Never replay a teardown. */
	bool valid = SEND(bool, scene, "isValid");
	bool active = SEND(bool, scene, "isActive");
	id settings = valid ? SEND(id, scene, "settings") : nil;
	bool foreground = settings && class_respondsToSelector(object_getClass(settings), sel_registerName("isForeground")) &&
	    SEND(bool, settings, "isForeground");
	static unsigned reports;
	if (reports < 4) {
		reports++;
		cepheus_zoom_log("hakios: widget teardown: matched activation failure valid=%d active=%d foreground=%d\n",
		    valid, active, foreground);
	}
	return valid && !active && foreground;
}

static void
widget_retry_reset(struct cepheus_widget_retry *slot)
{
	slot->last_attempt_ns = 0;
	slot->tearing_down = false;
	objc_storeWeak(&slot->host, nil);
	objc_storeWeak(&slot->scene, nil);
}

static void
widget_deactivate(id host, SEL cmd, id scene, id context)
{
	struct cepheus_widget_retry *slot = NULL, *empty = NULL;
	if (!pthread_main_np() || !scene) {
		widget_deactivate_original(host, cmd, scene, context);
		return;
	}
	uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	/* Long main-loop turns can alternate between widgets. Forget an isolated
	 * failure after 1.5 s. All state lives on the main queue. */
	const uint64_t window = 1500 * NSEC_PER_MSEC;
	for (unsigned i = 0; i < sizeof(widget_retries) / sizeof(*widget_retries); i++) {
		struct cepheus_widget_retry *candidate = &widget_retries[i];
		if (!candidate->tearing_down && (!candidate->last_attempt_ns || now - candidate->last_attempt_ns > window)) {
			empty = candidate;
			continue;
		}
		id owner = objc_loadWeak(&candidate->host);
		id current = objc_loadWeak(&candidate->scene);
		if (owner == host && current == scene) {
			/* Stock removes the delegate before invalidate:, but a synchronous
			 * callback for this exact dying pair must not start another activation. */
			if (candidate->tearing_down) return;
			slot = candidate;
			break;
		}
		if (!candidate->tearing_down && (!owner || !current)) empty = candidate;
	}
	if (!widget_activation_failure(host, scene, context) || (!slot && !empty)) {
		if (slot) widget_retry_reset(slot);
		widget_deactivate_original(host, cmd, scene, context);
		return;
	}
	if (!slot) {
		objc_storeWeak(&empty->host, host);
		objc_storeWeak(&empty->scene, scene);
		empty->last_attempt_ns = now;
		widget_deactivate_original(host, cmd, scene, context);
		return;
	}
	SEL teardown = sel_registerName("_tearDownScene");
	if (class_getMethodImplementation(object_getClass(host), teardown) != widget_teardown_imp) {
		widget_retry_reset(slot);
		widget_deactivate_original(host, cmd, scene, context);
		return;
	}
	slot->tearing_down = true;
	((void (*)(id, SEL))widget_teardown_imp)(host, teardown);
	widget_retry_reset(slot);
	static unsigned logged;
	if (logged < 8) {
		logged++;
		cepheus_zoom_log("hakios: widget teardown: repeated activation failure, scene cleared=%d\n",
		    SEND(id, host, "_scene") == nil);
	}
}

static void
cepheus_widget_retry_install(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) return;
	char *rest = args, *word;
	while ((word = strsep(&rest, " \t")) != NULL && strcmp(word, "sb_widget_teardown=1") != 0) {}
	if (!word) return;
	const char *host = "CHUISWidgetHostViewController", *method = "sceneDidDeactivate:withContext:";
	Class cls = objc_getClass(host);
	Ivar field = cls ? class_getInstanceVariable(cls, "_invalidated") : NULL;
	const char *type = field ? ivar_getTypeEncoding(field) : NULL;
	widget_invalidated_offset = field ? ivar_getOffset(field) : 0;
	widget_teardown_imp = cls ? class_getMethodImplementation(cls, sel_registerName("_tearDownScene")) : NULL;
	bool installed = type && !strcmp(type, "B") && widget_invalidated_offset > 0 &&
	    (size_t)widget_invalidated_offset < class_getInstanceSize(cls) &&
	    (uintptr_t)widget_teardown_imp == 0x203a7e0c4UL + slide &&
	    port_method_abi(host, "_tearDownScene", "v16@0:8") &&
	    port_method_abi(host, method, "v32@0:8@16@24") &&
	    port_method_abi(host, "_scene", "@16@0:8") &&
	    port_method_abi("FBScene", "settings", "@16@0:8") &&
	    port_method_abi("FBScene", "isActive", "B16@0:8") &&
	    port_method_abi("FBScene", "isValid", "B16@0:8") &&
	    replace_method(host, method, 0x203a7e1e4UL, (IMP)widget_deactivate, (IMP *)&widget_deactivate_original);
	cepheus_zoom_log("hakios: widget teardown: %s\n", installed ? "enabled" : "unsupported ABI, left alone");
}
