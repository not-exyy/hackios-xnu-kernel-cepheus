/* 24B156 SpringBoard button controllers, invoked on the main queue. The kernel supplies
 * debounced physical edges. The controller owns volume repeat, routing, HUD and sound mode. */
#include "button_action_reader.h"

static int button_log_fd = -1;
static unsigned pending_ringer, ringer_wait;
static int expected_mute;
static int ring_token = NOTIFY_TOKEN_INVALID, silent_token = NOTIFY_TOKEN_INVALID;

static void
button_log(const char *fmt, ...)
{
	va_list args;
	char buffer[256];
	va_start(args, fmt);
	int n = vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);
	if (n > 0) {
		write(button_log_fd >= 0 ? button_log_fd : 2, buffer,
		    (size_t)n < sizeof(buffer) ? (size_t)n : sizeof(buffer) - 1);
	}
}

static bool
button_getter(id object, const char *name, const char *abi)
{
	Method m = object ? class_getInstanceMethod(object_getClass(object), sel_registerName(name)) : NULL;
	return m && !strcmp(method_getTypeEncoding(m), abi);
}

static id
button_controller(const char *selector)
{
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	return button_getter(app, selector, "@16@0:8") ? SEND(id, app, selector) : NULL;
}

static int
published_mute(void)
{
	uint64_t ring, silent;
	if (ring_token == NOTIFY_TOKEN_INVALID || silent_token == NOTIFY_TOKEN_INVALID ||
	    notify_get_state(ring_token, &ring) || notify_get_state(silent_token, &silent) ||
	    ring > 1 || silent != 1 - ring) {
		return -1;
	}
	return (int)silent;
}

static void
button_ringer_tick(void)
{
	if (!ringer_wait && !pending_ringer) {
		return;
	}
	id control = button_controller("ringerControl");
	if (!button_getter(control, "_accessibilityIsRingerMuted", "B16@0:8") ||
	    !button_getter(control, "setRingerMuted:withFeedback:reason:clientType:", "v36@0:8B16B20@24I32")) {
		button_log("buttons-ui: ringer controller unavailable\n");
		pending_ringer = ringer_wait = 0;
		return;
	}
	int muted = SEND(BOOL, control, "_accessibilityIsRingerMuted");
	int reported = published_mute();
	if (ringer_wait) {
		if (muted == expected_mute && reported == expected_mute) {
			button_log("buttons-ui: ringer confirmed muted=%d media=%d\n", muted, reported);
			ringer_wait = 0;
		} else if (--ringer_wait == 0) {
			button_log("buttons-ui: ringer timeout requested=%d actual=%d media=%d\n", expected_mute, muted, reported);
		}
		return;
	}
	pending_ringer--;
	expected_mute = !muted;
	button_log("buttons-ui: ringer before=%d media=%d requested=%d\n", muted, reported, expected_mute);
	((void (*)(id, SEL, BOOL, BOOL, id, unsigned))objc_msgSend)(control,
	    sel_registerName("setRingerMuted:withFeedback:reason:clientType:"), expected_mute, YES, (id)CFSTR("RingerSwitchEvent"), 1);
	ringer_wait = 25;
}

static void
button_apply(uint32_t key, bool down)
{
	if (key == HAKIOS_BUTTON_RINGER) {
		if (pending_ringer < HAKIOS_BUTTON_ACTION_COUNT) {
			pending_ringer++;
		}
		return;
	}
	id volume = button_controller("volumeControl");
	if (!button_getter(volume, "handleVolumeButtonWithType:down:", "v28@0:8q16B24") ||
	    !button_getter(volume, "_effectiveVolume", "f16@0:8") ||
	    !button_getter(volume, "_isVolumeHUDVisible", "B16@0:8")) {
		button_log("buttons-ui: volume controller unavailable\n");
		return;
	}
	long button = key == HAKIOS_BUTTON_VOLUME_UP ? 102 : 103;
	float before = SEND(float, volume, "_effectiveVolume");
	((void (*)(id, SEL, long, BOOL))objc_msgSend)(volume, sel_registerName("handleVolumeButtonWithType:down:"), button, down);
	button_log("buttons-ui: volume key=%u down=%d before=%.4f after=%.4f HUD=%d\n", key, down,
	    before, SEND(float, volume, "_effectiveVolume"), SEND(BOOL, volume, "_isVolumeHUDVisible"));
	if (!down) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			id current = button_controller("volumeControl");
			if (current == volume) {
				button_log("buttons-ui: volume readback key=%u effective=%.4f HUD=%d\n", key,
				    SEND(float, current, "_effectiveVolume"), SEND(BOOL, current, "_isVolumeHUDVisible"));
			}
		});
	}
}

static void
button_ui_start(void)
{
	static dispatch_source_t timer;
	static struct button_action_reader reader;

	if (timer || !boot_arg_is_set("button_actions=1") || !boot_arg_is_set("buttons=1")) {
		return;
	}
	button_log_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	notify_register_check("com.apple.springboard.ringerstate", &ring_token);
	notify_register_check("com.apple.mediaexperience.silentmode", &silent_token);
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	if (!timer) {
		return;
	}
	dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC, 8 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		struct hakios_button_actions s;
		size_t size = sizeof(s);
		if (sysctlbyname(HAKIOS_BUTTON_ACTIONS_SYSCTL, &s, &size, NULL, 0) != 0 ||
		    size != sizeof(s) || s.version != HAKIOS_BUTTON_ACTIONS_VERSION || s.size != sizeof(s)) {
			if (reader.started) {
				button_log("buttons-ui: lost hardware snapshot\n");
				button_action_reset(&reader, button_apply);
				pending_ringer = 0;
			}
			return;
		}
		if (!reader.started) {
			button_log("buttons-ui: attached at sequence %llu\n", s.latest_seq);
		}
		if (!button_action_consume(&reader, &s, button_apply)) {
			button_log("buttons-ui: history gap at sequence %llu\n", s.latest_seq);
			pending_ringer = 0;
		}
		button_ringer_tick();
	});
	dispatch_resume(timer);
}
