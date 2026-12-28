#!/usr/bin/env python3
"""Materialize the Mi 9 Venus probe in the existing XNU camera translation unit."""
from pathlib import Path

HERE = Path(__file__).resolve().parent


def apply(source):
    # Reuse the camera's one boot-time SMR snapshot. This is diagnostic
    # only. A mapping operation would have to lock and recheck all slots.
    start = source.index("static void\nshow_smmu(void)")
    end = source.index("static void\nshow_plls(void)", start)
    check = source[start:end]
    token = "used[s2cr & 0xff] = true;"
    finish = "for (unsigned c = 0; c < contexts; c++)"
    if check.count(token) != 1 or check.count(finish) != 1:
        raise ValueError("Unexpected SMMU snapshot")
    check = check.replace(token, token + "\n\t\tif (!((stream ^ 0x2300u) & ~(mask | 0x60u))) venus_matches++;")
    check = check.replace(finish, "venus_unused = free_matches;\n\tvenus_slots = idr0 & 255;\n\t" + finish)
    source = (source[:start] + "static unsigned venus_matches, venus_unused, venus_slots;\n" +
              check + source[end:])
    # Limit the additional READ type to cmd-db checked ACTIVE addresses,
    # only via the internal snapshot array. No BCM writes via this path.
    gate = "(addresses[0] & 0xffff000f) != 0x30000"
    pos = source.index("static enum rpmh_sent\nrpmh_transfer_locked(")
    assert source.count(gate) == 1
    source = source.replace(gate, "(" + gate + " && !venus_bcm_read_ok(addresses))")
    helper = """static const uint32_t venus_bus_addr[13];
static uint32_t venus_crypto_addr[3];
static bool
venus_bcm_read_ok(const uint32_t *address)
{
	for (unsigned i = 0; i < 3; i++)
		if (address == &venus_crypto_addr[i] && (*address >> 16) == 5) return true;
	for (unsigned i = 3; i < 13; i++)
		if (address == &venus_bus_addr[i]) return true;
	return false;
}

"""
    source = source[:pos] + helper + source[pos:]
    entry = "static void\ncamera_thread(__unused void *parameter, __unused wait_result_t result)"
    where = "\tlook_around();\n\tif (level == 3)"
    if source.count(entry) != 1 or source.count(where) != 1 or "venus_survey(" in source:
        raise ValueError("Unexpected Darwin camera source")
    hfi = (HERE / "venus-hfi.c").read_text()
    hfi = hfi.replace('#include "venus-hfi.h"', (HERE / "venus-hfi.h").read_text())
    probe = (HERE / "venus-probe.c").read_text()
    session_header = (HERE / "venus-session.h").read_text().replace('#include "venus-hfi.h"', '')
    session = (HERE / "venus-session.c").read_text().replace('#include "venus-session.h"', session_header)
    marker = "/* Verify that the client sends"
    pre, post = probe.split(marker)
    source = source.replace("static bool\nrun_camera_session(void)", """static bool venus_app_busy, venus_quarantine;
static void venus_app_prepare(void);
static void venus_app_end(void);
static bool venus_quarantined(void)
{
	return __atomic_load_n(&venus_quarantine, __ATOMIC_ACQUIRE);
}
static bool
run_camera_session(void)""")
    source = source.replace("bool started = darwin_session();", """venus_app_prepare();
	bool started = !session_stopping() && !venus_quarantined() && darwin_session();
	venus_app_end();""")
    busy = "(__atomic_load_n(&session_state, __ATOMIC_ACQUIRE) & SESSION_ACTIVE)"
    if source.count(busy) != 2:
        raise ValueError("Unexpected camera stop barrier")
    source = source.replace(busy, "(" + busy + " || __atomic_load_n(&venus_app_busy,__ATOMIC_ACQUIRE))")
    code = "\n".join([hfi, session, (HERE / "venus-power.h").read_text(),
                      (HERE / "venus-uc.h").read_text(), (HERE / "venus-bus.h").read_text(),
                      (HERE / "venus-smmu.h").read_text(), (HERE / "venus-cc.h").read_text(),
                      (HERE / "venus-crypto.h").read_text(), (HERE / "venus-proxy.h").read_text(), pre,
                      (HERE / "venus-pas.h").read_text(), (HERE / "venus-boot.h").read_text(),
                      (HERE / "venus-nc.h").read_text(), (HERE / "venus-adopt.h").read_text(),
                      (HERE / "venus-pool.h").read_text(), (HERE / "venus-publish.h").read_text(),
                      (HERE / "venus-cp-lease.h").read_text(), (HERE / "venus-cp.h").read_text(),
                      (HERE / "venus-memory.h").read_text(), (HERE / "venus-cadence.h").read_text(),
                      (HERE / "venus-benchmark.h").read_text(),
                      (HERE / "venus-raw.h").read_text(), (HERE / "venus-sensor.h").read_text(),
                      (HERE / "venus-io.h").read_text(), (HERE / "venus-device.h").read_text(),
                      (HERE / "venus-run.h").read_text(), (HERE / "venus-live.h").read_text(), marker + post, ""])
    # Keep the private IMX586 reader exclusive through RX2 export.
    mark = "\tif (level == 5) {\n\t\tcamdev_make();"
    if source.count(mark) != 1:
        raise ValueError("Unexpected camera device registration")
    source = source.replace(mark, """\tuint32_t private_stage = 0, private_probe = 0;
	bool private_capture = level == 5 &&
	    PE_parse_boot_argn("venus_probe", &private_probe, sizeof(private_probe)) && private_probe == 1 &&
	    PE_parse_boot_argn("venus_stage", &private_stage, sizeof(private_stage)) &&
	    (private_stage >= 15 && private_stage <= 20);
	venus_app_mode = private_probe == 1 && private_stage == 21 && level == 5;
	if (level == 5 && !private_capture) {
		camdev_make();""")
    source = source.replace("uint32_t keep_mb = 24;", """uint32_t keep_mb = 24, clip_stage = 0;
		if (level == 5 && PE_parse_boot_argn("venus_stage", &clip_stage, sizeof(clip_stage)) &&
		    (clip_stage == 16 || clip_stage == 18 || clip_stage == 20)) keep_mb = 48;""")
    slot = 'if (fake) {\n\t\tsay("camera: cam=5 cam_fake=1'
    if source.count(slot) != 1:
        raise ValueError("Unexpected camera sensor selection")
    source = source.replace(slot, """if (private_capture && private_stage >= 17) {
		const char *want = private_stage < 19 ? "IMX481" : "S5K3T1";
		for (unsigned j = 0; j < sensor_count; j++)
			if (sensors[j].chip && !strcmp(sensors[j].chip,want)) select_sensor(j);
	}
	""" + slot)
    # The IFE owns a current and a queued target. Three slots leave only
    # one readable image: the launch of the writer can cost two SOFs.
    # Allow two additional READY images only for the app movie profile.
    ring = "#define RING                    3"
    latest = "(b < 0 || place[i].sequence > place[b].sequence)) {"
    if source.count(ring) != 1 or source.count("[RING]") != 3 or source.count(latest) != 1:
        raise ValueError("Unexpected camera ring layout")
    source = source.replace("[RING]", "[CAM_RING_MAX]").replace(ring,
        "#define CAM_RING_MAX 5\n#define RING (venus_app_mode ? CAM_RING_MAX : 3)")
    # Pick the latest frame on the first read. After the first full
    # read, consume an in-order backlog without changing capture times.
    source = source.replace(latest, """(b < 0 ||
                ((venus_app_mode && darwin_given && session_reader_full) ?
                place[i].sequence < place[b].sequence : place[i].sequence > place[b].sequence))) {""")
    # No register dump on frame 60 while the private reader is timing capture.
    marker = "static volatile bool darwin_open,"
    source = source.replace(marker, "static bool venus_private_stream, venus_app_mode;\n" + marker)
    source = source.replace("if (darwin_frames_done == 60) {", "if (darwin_frames_done == 60 && !venus_private_stream && !venus_app_mode) {")
    source = source.replace("if (level == 5 && !private_capture) {", "venus_private_stream = private_capture;\n\tif (level == 5 && !private_capture) {")
    marker = 'if (!sensor_table("on") || !exposure_write(lines, gain, frame_lines)) {'
    source = source.replace(marker, """if (venus_private_stream) {
		lck_mtx_lock(&darwin_lock);
		bool cancel = !darwin_open || session_stopping() || leaving;
		lck_mtx_unlock(&darwin_lock);
		if (cancel) return false;
	}
	""" + marker)
    return source.replace(entry, code + entry).replace(
        where, "\tlook_around();\n\tif (multi && !venus_app_mode) {\n\t\tunsigned idle = 0;\n\t\tif (__atomic_compare_exchange_n(&session_state, &idle, SESSION_ACTIVE, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {\n\t\t\tvenus_survey();\n\t\t\tif (!venus_quarantined()) __atomic_fetch_and(&session_state, ~SESSION_ACTIVE, __ATOMIC_RELEASE);\n\t\t}\n\t}\n\tif (venus_quarantined() || private_capture) {\n\t\tthread_terminate(current_thread());\n\t\treturn;\n\t}\n\tif (level == 3)")
