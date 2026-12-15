#ifndef HAKIOS_ADRENO640_RSC_H
#define HAKIOS_ADRENO640_RSC_H

#include "rpmh.h"

/* cepheus stock DT: apps_rsc/DRV2, <ACTIVE 2 SLEEP 3 WAKE 3 CONTROL 1>.
 * Xiaomi qcom-rpmh-mailbox.c assigns consecutive windows to the first three
 * groups and skips CONTROL. Read only programmed slots in these eight TCS. */
static void
adreno640_rsc_state(uint32_t cx, uint32_t mx)
{
	static const char *const names[] = { "active", "active", "sleep", "sleep", "sleep", "wake", "wake", "wake" };
	struct {
		uint32_t enabled, end_enabled, cx, mx;
		uint32_t data[RPMH_MOST_COMMANDS], msgid[RPMH_MOST_COMMANDS];
	} snapshot[8] = { 0 };
	const vm_size_t length = round_page(0xd00u + 0x3000);
	vm_offset_t base = ml_io_map_unmappable(0x18220000, length, VM_WIMG_IO);
	if (!base) {
		printf("adreno: could not map SM8150 APPS RSC DRV2\n");
		return;
	}
	hakios_rpmh_lock();
	uint32_t config = rd(base + 0x0c);
	unsigned tcs_count = (config >> (2 * 6)) & 0x3f;
	unsigned slots = (config >> 27) & 0x1f;
	bool valid = tcs_count >= 8 && slots > 0 && slots <= RPMH_MOST_COMMANDS;
	if (valid) {
		for (unsigned n = 0; n < 8; n++) {
			vm_offset_t tcs = base + 0xd00 + n * 672;
			snapshot[n].enabled = rd(tcs + TCS_CMD_ENABLE);
			for (unsigned j = 0; j < slots; j++) {
				uint32_t bit = 1u << j;
				if (!(snapshot[n].enabled & bit)) {
					continue;
				}
				uint32_t address = rd(tcs + TCS_CMD_ADDR(j));
				if (address != cx && address != mx) {
					continue;
				}
				if (address == cx) {
					snapshot[n].cx |= bit;
				} else {
					snapshot[n].mx |= bit;
				}
				snapshot[n].msgid[j] = rd(tcs + TCS_CMD_MSGID(j));
				snapshot[n].data[j] = rd(tcs + TCS_CMD_DATA(j));
			}
			snapshot[n].end_enabled = rd(tcs + TCS_CMD_ENABLE);
		}
	}
	hakios_rpmh_unlock();
	ml_io_unmap(base, length);
	printf("adreno: APPS RSC DRV2 config %#x: %u TCS, %u commands per TCS\n", config, tcs_count, slots);
	if (!valid) {
		printf("adreno: DRV2 configuration cannot describe the eight public TCS windows\n");
		return;
	}
	for (unsigned n = 0; n < 8; n++) {
		printf("adreno: DRV2 %s TCS%u CMD_ENABLE %#x, cx.lvl slots %#x, mx.lvl slots %#x\n",
		    names[n], n, snapshot[n].enabled, snapshot[n].cx, snapshot[n].mx);
		if (snapshot[n].end_enabled != snapshot[n].enabled || snapshot[n].enabled >> slots) {
			printf("adreno: TCS%u inconsistent CMD_ENABLE (end %#x); snapshot incomplete\n", n, snapshot[n].end_enabled);
			continue;
		}
		for (unsigned j = 0; j < slots; j++) {
			uint32_t bit = 1u << j;
			if ((snapshot[n].cx | snapshot[n].mx) & bit) {
				printf("adreno: TCS%u slot %u %s MSGID %#x DATA %#x\n", n, j,
				    snapshot[n].cx & bit ? "cx.lvl" : "mx.lvl", snapshot[n].msgid[j], snapshot[n].data[j]);
			}
		}
	}
	printf("adreno: only enabled public command slots sampled; applied AP rail votes remain unknown\n");
}

struct a640_tcs_history {
	uint32_t enabled, addr[RPMH_MOST_COMMANDS], msgid[RPMH_MOST_COMMANDS], data[RPMH_MOST_COMMANDS];
};

/* cepheus has precisely two ACTIVE sets. Only an idle observation of both
 * admits reading their contents. The local RPMh lock excludes XNU senders.
 * Unrelated resources' message IDs and data are never read. */
static bool
adreno640_history_idle(vm_offset_t tcs)
{
	uint32_t s0 = rd(tcs + TCS_STATUS), s1 = rd(tcs + 672 + TCS_STATUS);
	return s0 == 1 && s1 == 1;
}

static bool
adreno640_history_pass(vm_offset_t base, struct a640_tcs_history sets[2], uint32_t cx, uint32_t mx)
{
	if (!adreno640_history_idle(base)) return false;
	for (unsigned n = 0; n < 2; n++) {
		vm_offset_t tcs = base + n * 672;
		struct a640_tcs_history *s = &sets[n];
		s->enabled = rd(tcs + TCS_CMD_ENABLE);
		if (s->enabled >> RPMH_MOST_COMMANDS) return false;
		for (unsigned i = 0; i < RPMH_MOST_COMMANDS; i++) {
			s->addr[i] = rd(tcs + TCS_CMD_ADDR(i));
			if (s->addr[i] == cx || s->addr[i] == mx) {
				s->msgid[i] = rd(tcs + TCS_CMD_MSGID(i));
				s->data[i] = rd(tcs + TCS_CMD_DATA(i));
			}
		}
		if (rd(tcs + TCS_CMD_ENABLE) != s->enabled || !adreno640_history_idle(base)) return false;
	}
	return true;
}

static void
adreno640_rsc_history(void)
{
	uint32_t addr[A640_ARC_COUNT] = { 0 };
	struct a640_arc_rail rail[A640_ARC_COUNT];
	if (!adreno640_probe_rpmh(addr, rail, false) || !addr[A640_ARC_CX] || !addr[A640_ARC_MX] ||
	    addr[A640_ARC_CX] == addr[A640_ARC_MX]) return;
	const vm_size_t length = round_page(0xd00u + 672 + TCS_CMD_DATA(RPMH_MOST_COMMANDS - 1) + 4);
	vm_offset_t base = ml_io_map_unmappable(0x18220000, length, VM_WIMG_IO);
	if (!base) {
		printf("adreno: RSC history unavailable: mapping\n");
		return;
	}
	struct a640_tcs_history first[2] = { 0 }, second[2] = { 0 };
	hakios_rpmh_lock();
	uint32_t cfg = rd(base + 0x0c);
	bool geometry = ((cfg >> 12) & 0x3f) == 8 && (cfg >> 27) == RPMH_MOST_COMMANDS;
	bool stable = geometry && adreno640_history_pass(base + 0xd00, first, addr[A640_ARC_CX], addr[A640_ARC_MX]) &&
	    adreno640_history_pass(base + 0xd00, second, addr[A640_ARC_CX], addr[A640_ARC_MX]) &&
	    !memcmp(first, second, sizeof(first)) && rd(base + 0x0c) == cfg;
	hakios_rpmh_unlock();
	ml_io_unmap(base, length);
	if (!stable) {
		printf("adreno: RSC history unavailable: busy, changed or unsupported geometry (config %#x)\n", cfg);
		return;
	}
	printf("adreno: RSC history DRV2 config=%#x ACTIVE=2 slots=16 idle=1 stable=1\n", cfg);
	for (unsigned n = 0; n < 2; n++) {
		const struct a640_tcs_history *s = &first[n];
		unsigned nonzero = 0, matches = 0, comparable = 0;
		for (unsigned i = 0; i < RPMH_MOST_COMMANDS; i++) {
			nonzero += s->addr[i] != 0;
			if (s->addr[i] != addr[A640_ARC_CX] && s->addr[i] != addr[A640_ARC_MX]) continue;
			bool is_cx = s->addr[i] == addr[A640_ARC_CX];
			bool write = (s->msgid[i] & ~MSGID_RESPONSE) == MSGID_WRITE_4_BYTES;
			bool fits = write && s->data[i] < rail[is_cx ? A640_ARC_CX : A640_ARC_MX].count;
			matches++;
			comparable += fits;
			printf("adreno: RSC history TCS%u slot=%u %s enabled=%u MSGID=%#x DATA=%#x comparable=%u\n",
			    n, i, is_cx ? "cx.lvl" : "mx.lvl", (s->enabled >> i) & 1,
			    s->msgid[i], s->data[i], (unsigned)fits);
		}
		printf("adreno: RSC history TCS%u CMD_ENABLE=%#x nonzero=%u matches=%u comparable=%u\n",
		    n, s->enabled, nonzero, matches, comparable);
	}
	printf("adreno: RSC history retained slots only; applied AP rail votes unknown\n");
}
#endif
