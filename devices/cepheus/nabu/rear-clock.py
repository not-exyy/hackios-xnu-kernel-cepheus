#!/usr/bin/env python3
"""Guard each Mi 9 movie clock lease with activity, temperature and ownership checks."""
from pathlib import Path


def one(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Unexpected Darwin source around {old!r}")
    return text.replace(old, new)


CAMERA = r'''	/* Private command 5. One pulse per new complete frame, from its reader.
	 * The command carries no clock, duration or register values. */
	if (c.command == 5) {
		char name[32] = { 0 };
		proc_selfname(name, sizeof(name));
		if (c.bytes || c.c || c.d || c.a > 1 || uio_resid(uio) || strcmp(name, "cameracaptured"))
			return EINVAL;
		lck_mtx_lock(&darwin_lock);
		bool valid = !c.a || (darwin_open && darwin_streaming && !fake && !broken && !leaving &&
		    !session_stopping() && !darwin_switch_to && darwin_source == SOURCE_SENSOR &&
		    level == 5 && cepheus_camera() && c.b == hw_index &&
		    !session_errors && session_reader == proc_selfpid() && session_reader_full &&
		    clock_frame && darwin_ms() - clock_frame <= 150);
		clock_frame = 0;
		darwin_thermal_camera(valid && c.a);
		lck_mtx_unlock(&darwin_lock);
		return valid ? 0 : EINVAL;
	}
'''


def camera(s):
    k = 'static uint64_t session_reader_full;'
    s = one(s, k, k + '\nstatic uint64_t clock_frame;\nextern void darwin_thermal_camera(bool active);')
    for k in ('\tdarwin_streaming = false;\n\tdarwin_ask.focus_pending = false;',
              '\tdarwin_open = false;\n\tdarwin_wanted = false;',
              '\t\tdarwin_switch_to = c.a + 1;'):
        indent = k[:len(k) - len(k.lstrip())]
        s = one(s, k, k + '\n' + indent + 'clock_frame = 0;\n' + indent + 'darwin_thermal_camera(false);')
    k = '\t\t\tsession_errors++;'
    s = one(s, k, k + '\n\t\t\tclock_frame = 0;\n\t\t\tdarwin_thermal_camera(false);')
    k = '\t\tdelivered = ++session_full;'
    s = one(s, k, k + '\n\t\t\tclock_frame = darwin_last_read;')
    k = '\tif (c.command == DARWIN_CAMERA_EXPOSURE) {'
    s = one(s, k, CAMERA + k)
    k = '\t__atomic_fetch_or(&session_state, SESSION_STOP, __ATOMIC_ACQ_REL);'
    return one(s, k, k + '\n\tdarwin_thermal_camera(false);')


TICK = r'''/* The camera may publish a heartbeat. Only the thermal thread commits.
 * Zero means idle. One is a stop request. Only a verified restore
 * after a clean stop can re-arm this service for a new movie. */
static bool osm_camera, cam_repeat, cam_inhibited;
static uint64_t cam_pulse;
static bool cam_clock_ready;
void darwin_thermal_camera(bool active);
bool darwin_thermal_camera_ready(void);

bool
darwin_thermal_camera_ready(void)
{
	return __atomic_load_n(&cam_clock_ready, __ATOMIC_ACQUIRE);
}

void
darwin_thermal_camera(bool active)
{
	uint64_t old = __atomic_load_n(&cam_pulse, __ATOMIC_ACQUIRE);
	if (old == 1 || (!active && !old))
		return;
	uint64_t next = active ? mach_absolute_time() : 1;
	if (__atomic_compare_exchange_n(&cam_pulse, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
	    (!old || !active))
		thread_wakeup(&poke);
}

static bool
osm_cam_tick(int32_t hot, unsigned silent)
{
	uint64_t pulse = __atomic_load_n(&cam_pulse, __ATOMIC_ACQUIRE);
	uint64_t now = mach_absolute_time();
	ui_sleep = PERIOD_MS;
	if (!pulse)
		return true;
	if (cam_repeat && (pulse == 1 || cam_inhibited || hot >= 620)) {
		/* Thermal cutback is sticky for the remainder of this movie.
		 * Never reset the terminal shutdown or expired guard latch. */
		if (silent || !gx_sample_ok(hot, silent, false) || !darwin_backlight_awake() ||
		    darwin_loader_stop_requested() || __atomic_load_n(&osm_cancel, __ATOMIC_ACQUIRE))
			return false;
		if (!cam_inhibited) {
			__atomic_store_n(&cam_clock_ready, false, __ATOMIC_RELEASE);
			if (!osm_restore_rows() || !osm_rates(false, true)) return false;
			__atomic_store_n(&ui_guard, 0, __ATOMIC_RELEASE);
			if (__atomic_load_n(&osm_cancel, __ATOMIC_ACQUIRE)) return false;
			ui_raised = false;
			ui_begin = 0;
			osm_active = false;
			cam_inhibited = true;
			say("osm-cam: idle hottest=%d silent=0 restored=1\n", hot);
		}
		if (pulse == 1) {
			cam_inhibited = false;
			__atomic_store_n(&cam_pulse, 0, __ATOMIC_RELEASE);
		}
		return true;
	}
	if (pulse == 1 || now - pulse >= osm_ui_ms(450) || !osm_active ||
	    !gx_sample_ok(hot, silent, true) || hot >= 620 || !darwin_backlight_awake() ||
	    darwin_loader_stop_requested() || __atomic_load_n(&osm_cancel, __ATOMIC_ACQUIRE) ||
	    (rd(osm_domains[1].base + 0x704) & 0x3ff) != 156)
		return false;
	ui_sleep = 200;
	if (!ui_begin) {
		ui_begin = now;
		osm_finish = now + osm_ui_ms(70000);
		return osm_fingerprint() && osm_rates(false, true);
	}
	if (now >= osm_finish || !osm_rates(ui_raised, false))
		return false;
	if (!ui_raised && !osm_fingerprint())
		return false;

	/* Re-arm only following successful sensor, counter and ownership
	 * checks. CAS excludes a simultaneous expiry in osm_ui_timeout. */
	uint64_t prev = __atomic_load_n(&ui_guard, __ATOMIC_ACQUIRE);
	/* Stage 21 has a fresh full-frame receipt for each pulse. Renew
	 * only while the previous guard is still live. The 600 ms watchdog
	 * and temperature/ownership checks stay active for the whole clip. */
	if (cam_repeat && ui_raised && prev && now < prev)
		osm_finish = now + osm_ui_ms(70000);
	uint64_t end = MIN(osm_finish, pulse + osm_ui_ms(600));
	now = mach_absolute_time();
	if ((ui_raised && (!prev || now >= prev)) || now >= end ||
	    __atomic_load_n(&cam_pulse, __ATOMIC_ACQUIRE) == 1 ||
	    !__atomic_compare_exchange_n(&ui_guard, &prev, end, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return false;
	thread_call_enter_delayed(ui_timer, end);
	if (!ui_raised) {
		if (!osm_commit() || !osm_rates(true, true))
			return false;
		ui_raised = true;
		__atomic_store_n(&cam_clock_ready, true, __ATOMIC_RELEASE);
		say("osm-cam: active 7,6 hottest=%d budget_ms=70000 renewable=%u\n", hot, (unsigned)cam_repeat);
	}
	return __atomic_load_n(&cam_pulse, __ATOMIC_ACQUIRE) != 1 && !osm_cancelled();
}

'''

INIT = r'''	if (osm_arg("cam_clock", 0) == 1 && !osm_arg("osm_ui", 0)) {
		if (cepheus_cooling && tsens[0] && tsens[1] && osm_arg("cam_rear", 0) == 1 &&
		    osm_arg("cam", 0) == 5 && !osm_arg("cam_pattern", 0) && !osm_arg("cam_fake", 0) &&
		    !osm_arg("a640_interactive", 0) && !osm_arg("a640_touch_boost", 0) &&
		    !osm_arg("osm_ui_ro", 0) && osm_ui_allowed(true, true)) {
			ui_timer = thread_call_allocate(osm_ui_timeout, NULL);
			osm_camera = osm_ui = ui_timer != NULL;
			cam_repeat = osm_camera && osm_arg("venus_probe", 0) == 1 &&
			    osm_arg("venus_stage", 0) == 21;
			say("osm-cam: manual=%u repeat=%u\n", osm_arg("touchscreen", 0), (unsigned)cam_repeat);
		}
		say("osm-cam: profile=%u\n", (unsigned)osm_camera);
	}
'''


def thermal(s):
    # The automated Camera profile has no interactive GX client. Read
    # both TSENS banks directly, using the thermal worker's same rules.
    k = 'static bool\ngx_ui_enabled(void)'
    s = one(s, k, """bool darwin_thermal_venus_sample(int32_t *tenths);

bool
darwin_thermal_venus_sample(int32_t *tenths)
{
	if (!tenths || mode != 2 || !cepheus_cooling || gx_stop || !tsens[0] || !tsens[1] ||
	    __atomic_load_n(&gx_stopped, __ATOMIC_ACQUIRE)) return false;
	int32_t hot = TH_NONE;
""" + s[s.index("\tfor (unsigned c = 0; c < 2; c++)", s.index("\ndarwin_thermal_gx_sample(int32_t *tenths)\n{")):
        s.index("\tif (__atomic_load_n(&gx_stopped", s.index("\tfor (unsigned c = 0; c < 2; c++)", s.index("\ndarwin_thermal_gx_sample(int32_t *tenths)\n{")))] + """
	*tenths = hot;
	return gx_sample_ok(hot, 0, false) && !__atomic_load_n(&gx_stopped, __ATOMIC_ACQUIRE);
}

""" + k)
    s = one(s, 'osm_ui_allowed(bool ro)', 'osm_ui_allowed(bool ro, bool camera)')
    s = one(s, 'if (osm_ui_allowed(ro))', 'if (osm_ui_allowed(ro, false))')
    s = one(s, 'osm_arg("osm_ui_ro", 0) == (uint32_t)ro',
            'osm_arg("osm_ui_ro", 0) == (uint32_t)(ro && !camera)')
    k = 'uint32_t expected = ro ? 0u : 1u;'
    s = one(s, k, k + r'''
	bool manual = ro && camera && osm_arg("venus_probe", 0) == 1 &&
	    osm_arg("venus_stage", 0) == 21 && osm_arg("cam_rear_af", 0) == 2 &&
	    osm_arg("cam_front", 0) == 1 && osm_arg("button_actions", 0) == 1;
	uint32_t input = manual ? 1u : expected;''')
    s = one(s, 'osm_arg("touchscreen", 2) == expected && osm_arg("buttons", 2) == expected',
            'osm_arg("touchscreen", 2) == input && osm_arg("buttons", 2) == input')
    k = 'static bool\nosm_ui_idle('
    s = one(s, k, TICK + k)
    k = '\tif (osm_arg("osm_ui", 0) == 1 && !osm_arg("osm_test", 0)'
    s = one(s, k, INIT + k)
    k = '\t\tif (osm_active)\n\t\t\tosm_observe();'
    s = one(s, k, '''#if __has_include("a640-native/native-engine.h") || defined(DARWIN_OSM_MODEL)
		if (osm_camera && osm_ui && !cam_inhibited && !ui_begin && __atomic_load_n(&cam_pulse, __ATOMIC_ACQUIRE) > 1)
			osm_active = true;
#endif
''' + k)
    # No touch publication in this profile. Preserve the existing delayed
    # callback and the terminal loader-return cancellation path verbatim.
    k = '\t\tif (osm_ui && !osm_ui_tick(t, silent))\n\t\t\tosm_ui_disable();'
    s = one(s, k, '''		if (osm_ui && !(osm_camera ? osm_cam_tick(t, silent) : osm_ui_tick(t, silent))) {
			osm_ui_disable();
			if (osm_camera) {
				__atomic_store_n(&cam_clock_ready, false, __ATOMIC_RELEASE);
				__atomic_store_n(&cam_pulse, 1, __ATOMIC_RELEASE);
				say("osm-cam: idle hottest=%d silent=%u restored=%u\\n", t, silent,
				    (unsigned)!__atomic_load_n(&osm_held, __ATOMIC_ACQUIRE));
			}
		}''')
    k = 'void darwin_thermal_osm_restore(void) {}'
    return one(s, k, k + '\nvoid darwin_thermal_camera(bool active);\nvoid darwin_thermal_camera(__unused bool active) {}\nbool darwin_thermal_camera_ready(void);\nbool darwin_thermal_camera_ready(void) { return false; }')


def apply(src: Path):
    board = Path(src) / 'drivers/board'
    cam, th = board / 'camera.c', board / 'thermal.c'
    a, b = camera(cam.read_text()), thermal(th.read_text())
    cam.write_text(a)
    th.write_text(b)
