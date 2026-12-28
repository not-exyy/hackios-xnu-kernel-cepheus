/* Mi 9 SM8150 v2, APPS RPMh vote calculations. See venus-votes.md.
 * No IO, no clocks, no locks, no timers. The owner must serialize changes
 * and keep the input snapshots stable. No bandwidth is inferred from FPS. */
#ifndef CEPHEUS_VENUS_VOTES_H
#define CEPHEUS_VENUS_VOTES_H

#include <stdbool.h>
#include <stdint.h>

enum venus_bcm {
	VV_SH5, VV_SH2, VV_SN15, VV_SN3, VV_CN0, VV_MM3, VV_MM2, VV_SH0, VV_MC0, VV_ACV, VV_BCMS
};

struct venus_bcm_meta {
	uint32_t address, unit;
	uint16_t width;
	uint8_t vcd;
};

/* From the saved Mi 9 AOP survey. The caller must independently supply
 * matching metadata from the running instance, in the same order. */
static const struct venus_bcm_meta venus_bcm_mi9[VV_BCMS] = {
	{ 0x50028, 3910000, 32, 1 }, { 0x50034, 3910000, 8, 1 },
	{ 0x5007c, 530000, 8, 3 }, { 0x5004c, 530000, 8, 3 },
	{ 0x500a8, 20000, 4, 5 }, { 0x50090, 1670000, 32, 4 },
	{ 0x5008c, 1670000, 32, 4 }, { 0x5003c, 3910000, 64, 1 },
	{ 0x50000, 2050000, 16, 0 }, { 0x5000c, 1, 0, 11 },
};

/* Only the nodes to which Venus adds a demand and which feed a BCM.
 * Two separate nodes feed CN0. ACV shares the EBI sink with MC0. */
enum venus_bus_node {
	VV_APPS, VV_GEM_SNOC, VV_GEM, VV_CNOC, VV_SNOC, VV_CFG,
	VV_VENUS0, VV_MNOC_SF, VV_LLCC, VV_EBI, VV_NODES
};
static const struct {
	uint16_t cell;
	uint8_t bcm, width, ports;
} venus_vote_nodes[VV_NODES] = {
	{ 1, VV_SH5, 32, 2 }, { 10071, VV_SH2, 8, 1 }, { 161, VV_SN15, 8, 1 },
	{ 10036, VV_SN3, 8, 1 }, { 10035, VV_CN0, 8, 1 }, { 596, VV_CN0, 4, 1 },
	{ 63, VV_MM3, 32, 1 }, { 772, VV_MM2, 32, 1 }, { 770, VV_SH0, 16, 4 },
	{ 512, VV_MC0, 4, 4 },
};

enum { VV_ACTIVE, VV_SLEEP, VV_SETS };
enum { VV_MAX = 0x3fff, VV_APPS_ACV = 8, VV_ALL_NODES = (1u << VV_NODES) - 1,
	VV_ALL_BCMS = (1u << VV_BCMS) - 1 };
#define VV_VALID (1u << 29)
#define VV_COMMIT (1u << 30)

struct venus_vote_bw {
	uint64_t ab, ib;  /* sum of average rates and maximum peak in bytes/s */
};

struct venus_vote_set {
	uint32_t word[VV_BCMS]; /* valid, X, Y, without the transient commit bit */
	uint8_t mmcx;           /* selector, not a voltage */
};

struct venus_vote_peers {
	/* Snapshot excluding Venus. Keep fixed clients on other nodes in
	 * base, and also supply raw totals on each shared node. A final BCM
	 * word alone cannot recover the sum before rounding. */
	struct venus_vote_set base[VV_SETS];
	struct venus_vote_bw active_only[VV_NODES], dual[VV_NODES];
	uint32_t known_nodes, known_bcms[VV_SETS];
	struct venus_bcm_meta meta[VV_BCMS];
	uint16_t mmcx_levels[7];  /* exact AUX table without zero padding */
	uint32_t mmcx_address, rx2_generation;
	uint16_t rx2_cx_level, rx2_mx_level; /* raw AUX at the two lease selectors */
	uint8_t rx2_cx, rx2_mx;
	bool rx2_held, cam_accounted, mmcx_known, sleep_parents_held;
};

struct venus_vote_request {
	uint32_t iris_hz;               /* all-zero request releases Venus */
	uint32_t ddr_kbps, llcc_kbps;  /* governor outputs, decimal kB/s */
	bool pil_proxy;                 /* temporary PIL request in addition to VIDC */
};

enum venus_vote_result {
	VV_OK, VV_INVALID, VV_UNKNOWN, VV_PARENT, VV_CONFLICT, VV_BUSY, VV_UNCERTAIN
};

/* A separate generation for each prepared transition prevents an old
 * completion from freeing a newer claim. Zero-initialize once per owner.
 * The current RX2 generation must remain held throughout Venus use. */
struct venus_vote_owner {
	struct venus_vote_request held, pending;
	struct venus_vote_set requested[VV_SETS];
	uint32_t generation;
	uint64_t sequence;
	bool waiting, uncertain;
};

struct venus_vote_commands {
	uint32_t addr[VV_BCMS], data[VV_BCMS];
	unsigned count;
};
struct venus_vote_plan {
	struct venus_vote_set target[VV_SETS]; /* effective value for active and sleep */
	struct venus_vote_commands changed[VV_SETS];
	uint64_t sequence;
};

static inline uint64_t
venus_vote_div(uint64_t n, unsigned d)
{
	return n && n < d ? 1 : n / d;
}

static inline uint32_t
venus_vote_word(uint64_t x, uint64_t y)
{
	if (!x && !y)
		return 0;
	uint32_t a = x > VV_MAX ? VV_MAX : (uint32_t)x;
	uint32_t b = y > VV_MAX ? VV_MAX : (uint32_t)y;
	return VV_VALID | (a << 14) | b;
}

static inline bool
venus_vote_valid(uint32_t word)
{
	return !word || ((word & VV_VALID) && (word & 0x0fffffffu) &&
	    !(word & ~(VV_VALID | 0x0fffffffu)));
}

static inline uint32_t
venus_vote_max(uint32_t old, uint32_t demand)
{
	uint32_t ax = (old >> 14) & VV_MAX, ay = old & VV_MAX;
	uint32_t bx = (demand >> 14) & VV_MAX, by = demand & VV_MAX;
	return venus_vote_word(ax > bx ? ax : bx, ay > by ? ay : by);
}

static inline enum venus_vote_result
venus_vote_validate(const struct venus_vote_peers *p)
{
	if (!p->rx2_held || !p->rx2_generation || p->rx2_cx != 6 || p->rx2_mx != 4 ||
	    p->rx2_cx_level != 384 || p->rx2_mx_level != 256 || !p->sleep_parents_held)
		return VV_PARENT;
	if (!p->cam_accounted || !p->mmcx_known || p->known_nodes != VV_ALL_NODES ||
	    p->known_bcms[VV_ACTIVE] != VV_ALL_BCMS || p->known_bcms[VV_SLEEP] != VV_ALL_BCMS)
		return VV_UNKNOWN;
	/* On this handset the first MMCX selector >= LOW_SVS is 2. */
	if (p->mmcx_address != 0x30080 || p->mmcx_levels[0] ||
	    p->mmcx_levels[1] >= 64 || p->mmcx_levels[2] < 64)
		return VV_INVALID;
	for (unsigned i = 1; i < 7; i++)
		if (p->mmcx_levels[i] <= p->mmcx_levels[i - 1])
			return VV_INVALID;
	for (unsigned i = 0; i < VV_BCMS; i++) {
		const struct venus_bcm_meta *a = &p->meta[i], *b = &venus_bcm_mi9[i];
		if (a->address != b->address || a->unit != b->unit || a->width != b->width || a->vcd != b->vcd)
			return VV_INVALID;
		uint32_t active = p->base[VV_ACTIVE].word[i], sleep = p->base[VV_SLEEP].word[i];
		if (!venus_vote_valid(active) || !venus_vote_valid(sleep))
			return VV_INVALID;
		if (i == VV_ACV) {
			if (((active | sleep) & ~(VV_VALID | VV_MAX)) || (sleep & ~active))
				return VV_CONFLICT;
		} else if (venus_vote_max(active, sleep) != active) {
			return VV_CONFLICT;
		}
	}
	for (unsigned set = 0; set < VV_SETS; set++) {
		const struct venus_vote_set *v = &p->base[set];
		if (v->mmcx >= 7 || (v->word[VV_MC0] && !(v->word[VV_ACV] & VV_APPS_ACV)))
			return VV_CONFLICT;
	}
	return VV_OK;
}

static inline enum venus_vote_result
venus_vote_demand(const struct venus_vote_request *r, unsigned *level)
{
	/* Raw command DB levels. GDSC and the MMCX regulator require at
	 * least LOW_SVS even for the 200 MHz PIL proxy rate. */
	switch (r->iris_hz) {
	case 0:
		*level = 0;
		return r->ddr_kbps || r->llcc_kbps || r->pil_proxy ? VV_INVALID : VV_OK;
	case 200000000: case 240000000: *level = 64; break;
	case 338000000: *level = 128; break;
	case 365000000: *level = 192; break;
	case 444000000: *level = 256; break;
	case 533000000: *level = 384; break;
	default: return VV_INVALID;
	}
	if ((r->ddr_kbps && (r->ddr_kbps < 1000 || r->ddr_kbps > 6533000)) ||
	    (r->llcc_kbps && (r->llcc_kbps < 1000 || r->llcc_kbps > 6533000)))
		return VV_INVALID;
	return VV_OK;
}

static inline struct venus_vote_bw
venus_vote_node(const struct venus_vote_request *r, unsigned i)
{
	struct venus_vote_bw bw = { 0 };
	if (!r->iris_hz)
		return bw;
	/* The two performance clients each request AB=1000 kB/s. Each
	 * GDSC peaks at 1 kB/s on the configuration bus (max, not sum).
	 * The PIL proxy adds IB only, along 63 -> 512. */
	bw.ab = 1000000;
	if (i <= VV_CFG) {
		bw.ib = 1000;
	} else {
		bw.ib = r->pil_proxy ? 304000000 : 0;
		bw.ab += (uint64_t)(i == VV_EBI ? r->ddr_kbps : r->llcc_kbps) * 1000;
	}
	return bw;
}

static inline enum venus_vote_result
venus_vote_node_word(const struct venus_vote_peers *p, unsigned i, unsigned set,
    struct venus_vote_bw add, uint32_t *out)
{
	const unsigned b = venus_vote_nodes[i].bcm;
	const unsigned w = p->meta[b].width, unit = p->meta[b].unit;
	const unsigned width = venus_vote_nodes[i].width, ports = venus_vote_nodes[i].ports;
	struct venus_vote_bw active = set == VV_ACTIVE ? p->active_only[i] : (struct venus_vote_bw){ 0 };
	struct venus_vote_bw dual = p->dual[i];
	/* Bound both products and the sum of the two scaled contexts. */
	const uint64_t limit = UINT64_MAX / (2 * w);
	if (active.ab > limit || active.ib > limit || add.ab > limit || add.ib > limit ||
	    dual.ab > limit - add.ab || dual.ib > limit)
		return VV_INVALID;
	dual.ab += add.ab;
	if (dual.ib < add.ib)
		dual.ib = add.ib;
	uint64_t ab = venus_vote_div(active.ab * w, width * ports) +
	    venus_vote_div(dual.ab * w, width * ports);
	uint64_t ib = venus_vote_div((active.ib > dual.ib ? active.ib : dual.ib) * w, width);
	*out = venus_vote_word(venus_vote_div(ab, unit), venus_vote_div(ib, unit));
	return VV_OK;
}

/* Return the exact aggregate for these peers plus the requested VIDC
 * contribution. Always recalculate from the peers, even on release.
 * This is a calculation only. Check status before using the output. */
static inline enum venus_vote_result
venus_votes_aggregate(const struct venus_vote_peers *p, const struct venus_vote_request *r,
    struct venus_vote_set out[VV_SETS])
{
	if (!p || !r || !out)
		return VV_INVALID;
	enum venus_vote_result rc = venus_vote_validate(p);
	if (rc)
		return rc;
	unsigned level;
	rc = venus_vote_demand(r, &level);
	if (rc)
		return rc;
	unsigned selector = 0;
	while (selector < 7 && p->mmcx_levels[selector] < level)
		selector++;
	/* RX2 retains MX selector 4 (raw 256) on this Mi 9. Do not
	 * silently take or raise its parent floors. */
	if (selector == 7 || p->mmcx_levels[selector] > p->rx2_mx_level)
		return VV_PARENT;
	struct venus_vote_set result[VV_SETS];
	for (unsigned s = 0; s < VV_SETS; s++) {
		result[s] = p->base[s];
		if (result[s].mmcx < selector)
			result[s].mmcx = (uint8_t)selector;
		for (unsigned i = 0; i < VV_NODES; i++) {
			unsigned b = venus_vote_nodes[i].bcm;
			uint32_t raw, demand;
			rc = venus_vote_node_word(p, i, s, (struct venus_vote_bw){0}, &raw);
			if (rc)
				return rc;
			if (venus_vote_max(p->base[s].word[b], raw) != p->base[s].word[b])
				return VV_CONFLICT;
			rc = venus_vote_node_word(p, i, s, venus_vote_node(r, i), &demand);
			if (rc)
				return rc;
			result[s].word[b] = venus_vote_max(result[s].word[b], demand);
		}
		if (result[s].word[VV_MC0])
			result[s].word[VV_ACV] |= VV_VALID | VV_APPS_ACV;
	}
	out[0] = result[0];
	out[1] = result[1];
	return VV_OK;
}

/* Logical changed votes, grouped by the measured VCD. These two lists do
 * not program a wake/sleep cache or include the rail transition. */
static inline void
venus_vote_diff(const struct venus_vote_peers *p, const struct venus_vote_set *before,
    const struct venus_vote_set *after, struct venus_vote_commands *c)
{
	c->count = 0;
	for (unsigned vcd = 0; vcd <= 11; vcd++) {
		unsigned first = c->count;
		for (unsigned i = 0; i < VV_BCMS; i++) {
			if (p->meta[i].vcd != vcd || before->word[i] == after->word[i])
				continue;
			c->addr[c->count] = p->meta[i].address;
			c->data[c->count++] = after->word[i];
		}
		if (c->count > first)
			c->data[c->count - 1] |= VV_COMMIT;
	}
}

static inline bool
venus_votes_match(const struct venus_vote_set a[VV_SETS], const struct venus_vote_set b[VV_SETS])
{
	if (!a || !b)
		return false;
	for (unsigned s = 0; s < VV_SETS; s++) {
		if (a[s].mmcx != b[s].mmcx)
			return false;
		for (unsigned i = 0; i < VV_BCMS; i++)
			if (a[s].word[i] != b[s].word[i])
				return false;
	}
	return true;
}

static inline enum venus_vote_result
venus_votes_prepare(struct venus_vote_owner *owner, const struct venus_vote_peers *peers,
    const struct venus_vote_set current[VV_SETS], const struct venus_vote_request *next,
    struct venus_vote_plan *plan)
{
	if (!plan)
		return VV_INVALID;
	if (owner && owner->waiting)
		return VV_BUSY; /* leave any outstanding plan intact */
	struct venus_vote_set snapshot[VV_SETS];
	if (current == plan->target) {
		snapshot[0] = current[0];
		snapshot[1] = current[1];
		current = snapshot;
	}
	*plan = (struct venus_vote_plan){ 0 };
	if (!owner || !peers || !current || !next || owner->sequence == UINT64_MAX)
		return VV_INVALID;
	if (owner->uncertain)
		return VV_UNCERTAIN;
	if (owner->held.iris_hz && owner->generation != peers->rx2_generation)
		return VV_CONFLICT;
	struct venus_vote_set expected[VV_SETS];
	enum venus_vote_result rc = venus_votes_aggregate(peers, &owner->held, expected);
	if (rc)
		return rc;
	if (!venus_votes_match(expected, current))
		return VV_CONFLICT;
	rc = venus_votes_aggregate(peers, next, plan->target);
	if (rc)
		return rc;
	for (unsigned s = 0; s < VV_SETS; s++) {
		venus_vote_diff(peers, &current[s], &plan->target[s], &plan->changed[s]);
		owner->requested[s] = plan->target[s];
	}
	owner->generation = peers->rx2_generation;
	owner->pending = *next;
	owner->waiting = true;
	plan->sequence = ++owner->sequence;
	return VV_OK;
}

enum venus_vote_completion { VV_NOT_SENT, VV_CONFIRMED, VV_PARTIAL_OR_TIMEOUT };

static inline enum venus_vote_result
venus_votes_finish(struct venus_vote_owner *owner, uint64_t sequence, enum venus_vote_completion status,
    uint32_t generation, const struct venus_vote_set confirmed[VV_SETS])
{
	if (!owner || !owner->waiting || owner->sequence != sequence)
		return VV_CONFLICT;
	owner->waiting = false;
	if (status == VV_CONFIRMED && generation == owner->generation &&
	    venus_votes_match(owner->requested, confirmed))
		owner->held = owner->pending;
	else if (status != VV_NOT_SENT) {
		/* Preserve old and pending requests for reconciliation. Never
		 * assume that a missing reply means the write was ignored. */
		owner->uncertain = true;
		return VV_UNCERTAIN;
	}
	owner->pending = (struct venus_vote_request){ 0 };
	return VV_OK;
}
#endif
