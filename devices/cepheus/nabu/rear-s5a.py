#!/usr/bin/env python3
"""Extend the Mi 9 camera source with the stock shared S5A voltage floor.

The ACTIVE request belongs to this boot. The PMIC reports the aggregate,
which cannot be used to reconstruct or restore an individual DRV2 vote.
"""


def _one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unexpected camera driver near {old[:64]!r}")
    return source.replace(old, new)


S5A = r'''/* cepheus-v2.dtb: pm8150_s5 and cam-sensor@0 both specify 1904..2040 mV.
 * The codec can require 2040 mV. Do not disturb a higher in-range output.
 * No other driver in this XNU image programs smpa5 on DRV2. As for the
 * shared rails below, keep the ACTIVE request for the rest of the boot:
 * PMIC VSET is an aggregate, not a saved DRV2 request to write back.
 * Never request a mode, enable, disable, SLEEP or WAKE change here. */
static bool
cepheus_s5a_ready(void)
{
	static bool attempted;
	bool boot_state = false;
	if (cepheus_observe(PPID_S5A, true, &boot_state)) {
		return true;
	}
	if (!boot_state || attempted || !cepheus_main() || broken || leaving ||
	    (level != 2 && level != 4 && level != 5) || hw->vana.mv != 1904 ||
	    !hw->vana.rail || strcmp(hw->vana.rail, "smpa5") || !rail_is_shared(hw->vana.rail) ||
	    !rsc || !cmd_db || !cmd_db_bytes) {
		return false;
	}
	const struct cmd_db_entry *entry = darwin_cmd_db_find(cmd_db, cmd_db_bytes, "smpa5", CMD_DB_VRM, NULL);
	if (!entry || entry->address != 0x40000) {
		return false;
	}
	/* Xiaomi rpmh-regulator.c: VRM register zero is voltage in mV. Use
	 * a single waited write. Sending VRM reads can stall the active TCS. */
	const uint32_t address = entry->address, mv = 1904;
	enum rpmh_sent sent = RPMH_NOT_SENT;
	darwin_rpmh_lock();
	if (!attempted && !broken && !leaving && (rd(rsc + RSC_TCS_BASE) & (1u << CAMERA_TCS)) &&
	    rd(rsc + RSC_TCS(0) + TCS_STATUS) && !rd(rsc + RSC_TCS(0) + TCS_ENABLED)) {
		attempted = true;
		sent = rpmh_transfer_locked(1, &address, &mv, NULL);
	}
	darwin_rpmh_unlock();
	if (sent != RPMH_DONE) {
		say("camera: DRV2 smpa5 voltage %s, refusing sensor power\n",
		    sent == RPMH_NOT_SENT ? "not sent" : "not acknowledged");
		return false;
	}
	say("camera: DRV2 smpa5 1904 mV ACTIVE floor retained for this boot\n");
	/* A command acknowledgement alone is insufficient. Verify VSET,
	 * enable, mode and status before touching the first sensor GPIO. */
	return cepheus_regulated(PPID_S5A, true);
}

'''


def apply(source: str) -> str:
    """Return a modified copy of camera.c from the rear-camera port."""
    source = _one(source, "cepheus_regulated(uint16_t ppid, bool report)\n{",
                  "cepheus_observe(uint16_t ppid, bool report, bool *s5a_boot)\n{")
    source = _one(source, "\tif (report || !ready) {", r'''	/* This exact boot state permits requesting the DT floor. It does
	 * not allow sensor power-up, which still requires 1904..2040 mV. */
	if (s5a_boot) {
		*s5a_boot = ppid == PPID_S5A && mv == 1840 && ctl[5] == 6 && ctl[6] == 0x80 && status == 0x96;
	}
	if (report || !ready) {''')
    source = _one(source, "\treturn ready;\n}\n\n/* One of GPIO 3", r'''	return ready;
}

static bool
cepheus_regulated(uint16_t ppid, bool report)
{
	return cepheus_observe(ppid, report, NULL);
}

static bool cepheus_s5a_ready(void);

/* One of GPIO 3''')
    source = _one(source, r'''	return cepheus_regulated(PPID_L17A, true) && cepheus_regulated(cepheus_vana_ppid(), true) &&
	    (level < 4 || cepheus_regulated(PPID_L3C, true));''', r'''	return cepheus_regulated(PPID_L17A, true) && (level < 4 || cepheus_regulated(PPID_L3C, true)) &&
	    (main ? cepheus_s5a_ready() : cepheus_regulated(PPID_BOB, true));''')
    marker = "static bool\nrail_vote(const char *name, bool on)\n{"
    return _one(source, marker, S5A + marker)
