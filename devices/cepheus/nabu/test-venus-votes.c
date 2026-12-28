/* Host model only. Optional argument: an existing Mi 9 kernel.log produced
 * with the venus-power.h inventory. No device input, writes or RPMh calls. */
#include "venus-votes.h"
#ifdef NDEBUG
#error Tests require assertions
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The log gives a selector count and LOW_SVS index only. This table is
 * synthetic. It must never be treated as a measured MMCX AUX table. */
static struct venus_vote_peers fixture(void)
{
	struct venus_vote_peers p = {
		.known_nodes = VV_ALL_NODES, .known_bcms = {VV_ALL_BCMS, VV_ALL_BCMS},
		.mmcx_levels = {0, 16, 64, 128, 192, 256, 384},
		.mmcx_address = 0x30080, .rx2_cx_level = 384, .rx2_mx_level = 256,
		.rx2_generation = 1, .rx2_cx = 6, .rx2_mx = 4,
		.rx2_held = true, .cam_accounted = true, .mmcx_known = true, .sleep_parents_held = true,
	};
	memcpy(p.meta, venus_bcm_mi9, sizeof(p.meta));
	return p;
}

static const struct venus_vote_request idle = {0};
static const struct venus_vote_request proxy = {.iris_hz = 200000000, .pil_proxy = true};
static const struct venus_vote_request nominal = {.iris_hz = 240000000};

static void verify_metadata(const char *path)
{
	static const char *names[] = {"SH5", "SH2", "SN15", "SN3", "CN0", "MM3", "MM2", "SH0", "MC0", "ACV"};
	FILE *fp = fopen(path, "r");
	assert(fp);
	char line[2048];
	unsigned seen = 0, summaries = 0, leases = 0, mmcx = 0;
	while (fgets(line, sizeof(line), fp)) {
		char name[16], extra;
		unsigned addr, unit, width, vcd;
		if (!strncmp(line, "venus-power: bcm=", 17)) {
			assert(sscanf(line, "venus-power: bcm=%15s addr=%x unit=%u width=%u vcd=%u %c",
			    name, &addr, &unit, &width, &vcd, &extra) == 5);
			assert(seen < VV_BCMS && !summaries && !strcmp(names[seen], name));
			const struct venus_bcm_meta *m = &venus_bcm_mi9[seen++];
			assert(addr == m->address && unit == m->unit && width == m->width && vcd == m->vcd);
		}
		if (!strcmp(line, "venus-power: arc=mmcx.lvl addr=0x30080 levels=7 ge64_index=2\n"))
			mmcx++;
		if (!strncmp(line, "venus-power: cmd_db_bytes=", 26)) {
			assert(seen == VV_BCMS && strstr(line, " invalid_mask=0 mmio=0 votes=0 resets=0\n"));
			summaries++;
		}
		if (strstr(line, "camera: RX2 ACTIVE CX=6 MX=4 verified, no shared rail write"))
			leases++;
	}
	assert(!ferror(fp) && !fclose(fp));
	assert(seen == VV_BCMS && summaries == 1 && mmcx == 1 && leases);
	puts("Mi 9 log matches BCM metadata, MMCX count and RX2 lease profile only");
}

static void check_proxy(void)
{
	struct venus_vote_peers p = fixture();
	struct venus_vote_owner o = {0};
	struct venus_vote_plan plan;
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &plan) == VV_OK);
	static const uint32_t expected[] = {
		0x20004001, 0x20004001, 0x20004001, 0x20004001, 0x200c8001,
		0x200040b6, 0x200040b6, 0x20004136, 0x20004251, 0x20000008,
	};
	static const unsigned order[] = {VV_MC0, VV_SH5, VV_SH2, VV_SH0, VV_SN15, VV_SN3,
	    VV_MM3, VV_MM2, VV_CN0, VV_ACV};
	for (unsigned s = 0; s < VV_SETS; s++) {
		assert(plan.target[s].mmcx == 2);
		assert(!memcmp(plan.target[s].word, expected, sizeof(expected)));
		assert(plan.changed[s].count == VV_BCMS);
		for (unsigned i = 0; i < VV_BCMS; i++) {
			unsigned b = order[i];
			bool last = i == 0 || i == 3 || i == 5 || i == 7 || i == 8 || i == 9;
			assert(plan.changed[s].addr[i] == p.meta[b].address);
			assert(plan.changed[s].data[i] == (expected[b] | (last ? VV_COMMIT : 0)));
		}
	}
	struct venus_vote_set live[VV_SETS];
	memcpy(live, plan.target, sizeof(live));
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_OK);
	assert(venus_votes_prepare(&o, &p, live, &nominal, &plan) == VV_OK);
	assert(plan.changed[0].count == 4 && plan.changed[1].count == 4);
	assert(plan.target[0].word[VV_MC0] == 0x20004000 && plan.target[0].word[VV_ACV] == 0x20000008);
	assert(plan.changed[0].data[0] == 0x60004000 && plan.changed[0].data[1] == 0x60004000);
	assert(plan.changed[0].data[2] == 0x20004000 && plan.changed[0].data[3] == 0x60004000);
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_OK);
	memcpy(live, plan.target, sizeof(live));
	assert(venus_votes_prepare(&o, &p, live, &idle, &plan) == VV_OK);
	assert(plan.target[0].mmcx == 0 && plan.changed[0].count == 10);
	for (unsigned i = 0; i < VV_BCMS; i++)
		assert(!(plan.changed[0].data[i] & ~VV_COMMIT));
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_OK);
	assert(!o.held.iris_hz);
}

static void check_shared(void)
{
	struct venus_vote_peers p = fixture();
	struct venus_vote_owner o = {0};
	struct venus_vote_plan plan;
	struct venus_vote_set live[VV_SETS];
	/* A known camera SF contribution crosses node 772. Another APPS
	 * client contributes only when awake. GMU votes are a different
	 * voter and do not enter either APPS sum. */
	p.dual[VV_MNOC_SF].ab = 5000000;
	p.active_only[VV_MNOC_SF].ab = 7000000;
	p.active_only[VV_LLCC] = (struct venus_vote_bw){7800000, 402000000};
	p.base[VV_ACTIVE].word[VV_MM2] = 0x2001c000;  /* X=7 */
	p.base[VV_SLEEP].word[VV_MM2] = 0x20008000;   /* X=2 */
	p.base[VV_ACTIVE].word[VV_SH0] = 0x2000419b;  /* X=1 Y=411 */
	p.base[VV_ACTIVE].word[VV_ACV] = 0x20000021;  /* unrelated bits */
	p.base[VV_ACTIVE].word[VV_CN0] = 0x20190005;  /* other nodes dominate */
	p.base[VV_ACTIVE].mmcx = 5;
	p.base[VV_SLEEP].mmcx = 3;
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &plan) == VV_OK);
	assert(plan.target[0].word[VV_SH0] == 0x2000819b);  /* X=2, not max(1,1) */
	assert(plan.target[1].word[VV_SH0] == 0x20004136);
	assert(plan.target[0].word[VV_MM2] == 0x2001c0b6 && plan.target[1].word[VV_MM2] == 0x2000c0b6);
	assert(plan.target[0].word[VV_ACV] == 0x20000029 && plan.target[1].word[VV_ACV] == 0x20000008);
	assert(plan.target[0].word[VV_CN0] == 0x20190005);
	assert(plan.target[0].mmcx == 5 && plan.target[1].mmcx == 3);
	memcpy(live, plan.target, sizeof(live));
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_OK);
	/* New peer demand after Venus acquisition: a stale aggregate must
	 * not be released. Then supply the coordinator's updated snapshot. */
	p.dual[VV_MNOC_SF].ab = 25000000;
	p.base[VV_ACTIVE].word[VV_MM2] = 0x2004c000;  /* X=19 */
	p.base[VV_SLEEP].word[VV_MM2] = 0x20038000;   /* X=14 */
	assert(venus_votes_prepare(&o, &p, live, &idle, &plan) == VV_CONFLICT);
	assert(!plan.sequence && !o.waiting && o.held.iris_hz);
	live[0].word[VV_MM2] = 0x2004c0b6;           /* X=19 */
	live[1].word[VV_MM2] = 0x2003c0b6;           /* X=15 */
	assert(venus_votes_prepare(&o, &p, live, &idle, &plan) == VV_OK);
	for (unsigned s = 0; s < VV_SETS; s++) {
		assert(!memcmp(plan.target[s].word, p.base[s].word, sizeof(p.base[s].word)));
		assert(plan.target[s].mmcx == p.base[s].mmcx);
	}
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_OK);
}

/* On SH0 and MC0 the ratios width/(ports*node_width) equal 1,
 * and width/node_width equals 4. Check the two paths independently
 * without the implementation's tables, normalizer or packing helpers. */
static uint32_t memory_vote(uint64_t ab, uint64_t ib, unsigned unit)
{
	uint64_t x = ab / unit, y = 4 * ib / unit;
	if (ab && !x) x = 1;
	if (ib && !y) y = 1;
	if (x > 16383) x = 16383;
	if (y > 16383) y = 16383;
	return x || y ? 0x20000000u + (uint32_t)(16384 * x + y) : 0;
}

static void check_memory(void)
{
	for (unsigned i = 0; i < 8192; i++) {
		struct venus_vote_peers p = fixture();
		struct venus_vote_request r = nominal;
		struct venus_vote_set result[VV_SETS];
		r.pil_proxy = (i & 1) != 0;
		r.llcc_kbps = 1000 + (i * 919u) % 6532001;
		r.ddr_kbps = 1000 + (i * 37037u) % 6532001;
		for (unsigned j = 0; j < 2; j++) {
			unsigned node = j ? VV_LLCC : VV_EBI;
			unsigned bcm = j ? VV_SH0 : VV_MC0;
			unsigned unit = j ? 3910000 : 2050000;
			struct venus_vote_bw a = {(uint64_t)i * 1100003, (uint64_t)i * 99613};
			struct venus_vote_bw d = {(uint64_t)i * 340001, (uint64_t)i * 102181};
			p.active_only[node] = a;
			p.dual[node] = d;
			p.base[VV_ACTIVE].word[bcm] = memory_vote(a.ab + d.ab, d.ib, unit);
			p.base[VV_SLEEP].word[bcm] = memory_vote(d.ab, d.ib, unit);
		}
		if (i)
			p.base[VV_ACTIVE].word[VV_ACV] = p.base[VV_SLEEP].word[VV_ACV] = 0x20000008;
		assert(venus_votes_aggregate(&p, &r, result) == VV_OK);
		for (unsigned s = 0; s < 2; s++) {
			uint64_t sum = (uint64_t)i * (s ? 340001 : 1440004) + 1000000;
			uint64_t peak = (uint64_t)i * 102181;
			if (r.pil_proxy && peak < 304000000) peak = 304000000;
			assert(result[s].word[VV_MC0] == memory_vote(sum + r.ddr_kbps * 1000ull, peak, 2050000));
			assert(result[s].word[VV_SH0] == memory_vote(sum + r.llcc_kbps * 1000ull, peak, 3910000));
		}
		assert(venus_votes_aggregate(&p, &idle, result) == VV_OK);
		assert(venus_votes_match(result, p.base));
	}
}

static void check_failure(void)
{
	struct venus_vote_owner o = {0};
	struct venus_vote_peers p = fixture();
	struct venus_vote_plan a, b;
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &a) == VV_OK);
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &b) == VV_BUSY);
	assert(venus_votes_finish(&o, a.sequence, VV_NOT_SENT, p.rx2_generation, NULL) == VV_OK && !o.held.iris_hz);
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &b) == VV_OK);
	assert(venus_votes_finish(&o, a.sequence, VV_CONFIRMED, p.rx2_generation, a.target) == VV_CONFLICT && o.waiting);
	assert(venus_votes_finish(&o, b.sequence, VV_CONFIRMED, p.rx2_generation, b.target) == VV_OK);
	p.rx2_generation++;
	assert(venus_votes_prepare(&o, &p, b.target, &idle, &a) == VV_CONFLICT);
	p.rx2_generation--;
	assert(venus_votes_prepare(&o, &p, b.target, &idle, &a) == VV_OK);
	assert(venus_votes_finish(&o, a.sequence, VV_NOT_SENT, p.rx2_generation, NULL) == VV_OK && o.held.iris_hz);
	assert(venus_votes_prepare(&o, &p, b.target, &idle, &a) == VV_OK);
	assert(venus_votes_finish(&o, a.sequence, VV_PARTIAL_OR_TIMEOUT, p.rx2_generation, NULL) == VV_UNCERTAIN);
	assert(o.held.iris_hz && o.uncertain);
	assert(venus_votes_prepare(&o, &p, b.target, &idle, &a) == VV_UNCERTAIN);
	assert(!a.sequence && !a.changed[0].count);
}

static void check_confirmation(void)
{
	struct venus_vote_peers p = fixture();
	struct venus_vote_owner o = {0};
	struct venus_vote_plan plan;
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &plan) == VV_OK);
	plan.target[VV_SLEEP].word[VV_MC0] ^= 1;
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_UNCERTAIN);
	assert(!o.held.iris_hz && o.pending.iris_hz && o.uncertain);
	o = (struct venus_vote_owner){0};
	assert(venus_votes_prepare(&o, &p, p.base, &proxy, &plan) == VV_OK);
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation, plan.target) == VV_OK);
	assert(venus_votes_prepare(&o, &p, plan.target, &idle, &plan) == VV_OK);
	assert(venus_votes_finish(&o, plan.sequence, VV_CONFIRMED, p.rx2_generation + 1, plan.target) == VV_UNCERTAIN);
	assert(o.held.iris_hz && o.uncertain);
}

static void check_inputs(void)
{
	struct venus_vote_set sets[VV_SETS];
	struct venus_vote_peers p = fixture();
	struct venus_vote_request r = nominal;
	const unsigned mhz[] = {200, 240, 338, 365, 444};
	const unsigned selector[] = {2, 2, 3, 4, 5};
	for (unsigned i = 0; i < 5; i++) {
		r.iris_hz = mhz[i] * 1000000;
		assert(venus_votes_aggregate(&p, &r, sets) == VV_OK && sets[0].mmcx == selector[i]);
	}
	r.iris_hz = 533000000;
	assert(venus_votes_aggregate(&p, &r, sets) == VV_PARENT);
	r.iris_hz = 225000000;
	assert(venus_votes_aggregate(&p, &r, sets) == VV_INVALID);
	r = nominal;
	r.ddr_kbps = r.llcc_kbps = 6533000;
	assert(venus_votes_aggregate(&p, &r, sets) == VV_OK);
	assert(((sets[0].word[VV_SH0] >> 14) & VV_MAX) == 1671);
	assert(((sets[0].word[VV_MM3] >> 14) & VV_MAX) == 3912);
	assert(((sets[0].word[VV_MC0] >> 14) & VV_MAX) == 3187);
	r.llcc_kbps++;
	assert(venus_votes_aggregate(&p, &r, sets) == VV_INVALID);
	r = idle;
	r.pil_proxy = true;
	assert(venus_votes_aggregate(&p, &r, sets) == VV_INVALID);
#define REJECT(change, rc) do { p = fixture(); change; assert(venus_votes_aggregate(&p, &proxy, sets) == (rc)); } while (0)
	REJECT(p.cam_accounted = false, VV_UNKNOWN);
	REJECT(p.mmcx_known = false, VV_UNKNOWN);
	REJECT(p.known_nodes ^= 1u << VV_EBI, VV_UNKNOWN);
	REJECT(p.known_bcms[1] ^= 1u << VV_CN0, VV_UNKNOWN);
	REJECT(p.rx2_held = false, VV_PARENT);
	REJECT(p.sleep_parents_held = false, VV_PARENT);
	REJECT(p.rx2_mx = 3, VV_PARENT);
	REJECT(p.rx2_mx_level = 128, VV_PARENT);
	REJECT(p.rx2_cx_level = 256, VV_PARENT);
	REJECT(p.mmcx_address = 0x30010, VV_INVALID);
	REJECT(p.rx2_cx = 7, VV_PARENT);
	REJECT(p.mmcx_levels[3] = 64, VV_INVALID);
	REJECT(p.meta[VV_ACV].width = 1, VV_INVALID);
	REJECT(p.meta[VV_SH5].unit = 0, VV_INVALID);
	REJECT(p.meta[VV_CN0].vcd++, VV_INVALID);
	REJECT(p.base[0].word[VV_MC0] = VV_VALID | 1, VV_CONFLICT);
	REJECT(p.base[0].word[VV_ACV] = VV_VALID | 0x4000, VV_CONFLICT);
	REJECT(p.base[0].word[VV_SH0] = VV_COMMIT, VV_INVALID);
	REJECT(p.dual[VV_CFG].ib = 1, VV_CONFLICT);
	REJECT(p.dual[VV_LLCC].ab = UINT64_MAX, VV_INVALID);
	REJECT(p.active_only[VV_LLCC].ib = UINT64_MAX, VV_INVALID);
#undef REJECT
	assert(venus_vote_word(UINT64_MAX, UINT64_MAX) == 0x2fffffffu);
}

int main(int argc, char **argv)
{
	assert(argc <= 2);
	if (argc == 2)
		verify_metadata(argv[1]);
	check_proxy();
	check_shared();
	check_memory();
	check_failure();
	check_inputs();
	check_confirmation();
	puts("Mi 9 Venus vote model passed (synthetic loads, no IO)");
}
