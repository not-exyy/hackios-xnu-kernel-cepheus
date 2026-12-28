/* Read the APPS DRV2 ACTIVE vote twice via the same serialized TCS as CAMCC.
 * This is a snapshot of the aggregate, never a set of per-client requests.
 * There is no SLEEP/WAKE read or change here. */
#ifndef CEPHEUS_VENUS_BUS_H
#define CEPHEUS_VENUS_BUS_H
static const char *const venus_bus_name[] = {
	"cx.lvl", "mx.lvl", "mmcx.lvl", "SH5", "SH2", "SN15", "SN3", "CN0",
	"MM3", "MM2", "SH0", "MC0", "ACV"
};
static const uint32_t venus_bus_addr[] = {
	0x30000, 0x30010, 0x30080, 0x50028, 0x50034, 0x5007c, 0x5004c, 0x500a8,
	0x50090, 0x5008c, 0x5003c, 0x50000, 0x5000c
};
enum { VENUS_NRES = sizeof(venus_bus_addr) / sizeof(*venus_bus_addr) };
_Static_assert(VENUS_NRES == sizeof(venus_bus_name)/sizeof(*venus_bus_name), "resource count");
struct venus_active {
	uint32_t raw[VENUS_NRES];
	uint16_t mmcx[16];
	unsigned levels;
};

#ifndef VENUS_PROXY_TEST
static bool
venus_active_read(struct venus_active *r)
{
	uint64_t lease = 0;
	if (!sm8150() || !rsc || !cmd_db || leaving || RSC_PHYS != 0x18220000 ||
	    RSC_TCS_BASE != 0xd00 || !PE_parse_boot_argn("gpu_lease_pa", &lease, sizeof(lease)) ||
	    !camera_rx2_held(lease)) {
		say("venus-bus: invalid RX2 lease or RSC\n");
		return false;
	}
	for (unsigned i = 0; i < VENUS_NRES; i++) {
		unsigned s;
		const struct cmd_db_entry *e = venus_power_find(cmd_db, cmd_db_bytes,
		    venus_bus_name[i], i < 3 ? CMD_DB_ARC : CMD_DB_BCM, &s);
		if (!e || e->address != venus_bus_addr[i]) return false;
	}
	if (rpmh_resource("mmcx.lvl", r->mmcx, 16, &r->levels) != venus_bus_addr[2] ||
	    !r->levels || r->levels > 16) return false;
	for (unsigned i = 0; i < r->levels; i++)
		say("venus-bus: mmcx index=%u level=%u\n", i, (unsigned)r->mmcx[i]);
	uint32_t check[VENUS_NRES] = {0};
	unsigned good = 0, stable = 0;
	darwin_rpmh_lock();
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < VENUS_NRES; i++) {
			if (leaving || rpmh_transfer_locked(1, &venus_bus_addr[i], NULL,
			    pass ? &check[i] : &r->raw[i]) != RPMH_DONE) goto finish;
			good++;
			if (pass && check[i] == r->raw[i]) stable++;
		}
	}
finish:
	darwin_rpmh_unlock();
	for (unsigned i = 0; i < VENUS_NRES && i < good; i++)
		say("venus-bus: name=%s active=%#x repeat=%#x\n", venus_bus_name[i], r->raw[i], check[i]);
	say("venus-bus: completed=%u stable=%u writes=0\n", good, stable);
	return good == 2 * VENUS_NRES && stable == VENUS_NRES && r->raw[0] == 6 &&
	    r->raw[1] == 4 && r->raw[2] < r->levels && camera_rx2_held(lease);
}
#endif
#endif
