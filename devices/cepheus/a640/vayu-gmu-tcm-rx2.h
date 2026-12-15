/* SPDX-License-Identifier: APSL-2.0
 * Cepheus legacy GMU TCM staging. Preserve CM3 reset and the original TCM.
 * The word runs are from the verified stock a640_gmu.bin used by RX2.
 */
enum {
	V640_GMU_ITCM_HOST = 0x02c6d000, V640_GMU_DTCM_HOST = 0x02c71000,
	V640_GMU_RESET = 0x02c7e000, V640_GMU_FIRMWARE_RESULT = 0x02c7e070,
	V640_GMU_HFI_STATUS = 0x02c7e600, V640_GMU_FENCE_STATUS = 0x02c8ec4c,
	V640_GMU_RSCC_BUSY = 0x02c8d404, V640_GMU_AO_LO = 0x02c7e220,
	V640_GMU_TCM_CHUNK = 256, V640_GMU_TCM_WORDS = 5464,
};
#include "vayu-gmu-cold-rx2.h"

#define V640_TCM_SEGMENT(address, blob) { address, sizeof(blob) / sizeof(blob[0]), blob }
static const struct v640_tcm_segment {
	uint32_t address, words;
	const uint32_t *stock;
} v640_tcm_segments[] = {
	V640_TCM_SEGMENT(V640_GMU_ITCM_HOST, v640_gmu_fw_0),
	V640_TCM_SEGMENT(V640_GMU_ITCM_HOST + 0x200, v640_gmu_fw_1),
	V640_TCM_SEGMENT(V640_GMU_ITCM_HOST + 0x400, v640_gmu_fw_2),
	V640_TCM_SEGMENT(V640_GMU_DTCM_HOST, v640_gmu_fw_4),
	V640_TCM_SEGMENT(V640_GMU_DTCM_HOST + 0x3fe0, v640_gmu_fw_5),
};
#undef V640_TCM_SEGMENT
_Static_assert((sizeof(v640_gmu_fw_0) + sizeof(v640_gmu_fw_1) + sizeof(v640_gmu_fw_2) +
    sizeof(v640_gmu_fw_4) + sizeof(v640_gmu_fw_5)) / 4 == V640_GMU_TCM_WORDS, "stock TCM length");

static bool
v640_tcm_idle(struct v640_smmu_report *r)
{
	v640_worker.count = 0;
	v640_worker_add(V640_GMU_RESET);
	v640_worker_add(V640_GMU_FIRMWARE_RESULT);
	v640_worker_add(V640_GMU_HFI_STATUS);
	v640_worker_add(V640_GMU_FENCE_STATUS);
	v640_worker_add(V640_GMU_RSCC_BUSY);
	v640_worker_add(V640_GMU_AO_LO);
	if (!v640_domain_run(r))
		return false;
	r->gmu_tcm.reset = v640_worker.items[0].value;
	r->gmu_tcm.fw = v640_worker.items[1].value;
	r->gmu_tcm.hfi = v640_worker.items[2].value;
	r->gmu_tcm.fence = v640_worker.items[3].value;
	r->gmu_tcm.rscc = v640_worker.items[4].value;
	const uint32_t ao = v640_worker.items[5].value;
	v640_rx_delay(100);
	v640_worker.count = 0;
	v640_worker_add(V640_GMU_AO_LO);
	if (!v640_domain_run(r))
		return false;
	r->gmu_tcm.ao_moved = ao != UINT32_MAX && v640_worker.items[0].value != UINT32_MAX &&
	    ao != v640_worker.items[0].value;
	return r->gmu_tcm.reset == 1 && !r->gmu_tcm.fw && !r->gmu_tcm.hfi &&
	    !r->gmu_tcm.fence && !r->gmu_tcm.rscc && r->gmu_tcm.ao_moved;
}

enum v640_tcm_op { V640_TCM_SAVE, V640_TCM_WRITE, V640_TCM_RESTORE };

static bool
v640_tcm_transfer(struct v640_smmu_report *r, uint32_t *saved, enum v640_tcm_op op)
{
	unsigned offset = 0;
	bool equal = true;
	for (unsigned i = 0; i < sizeof(v640_tcm_segments) / sizeof(v640_tcm_segments[0]); ++i) {
		const struct v640_tcm_segment *seg = &v640_tcm_segments[i];
		for (unsigned at = 0; at < seg->words; ) {
			unsigned words = seg->words - at;
			if (words > V640_GMU_TCM_CHUNK)
				words = V640_GMU_TCM_CHUNK;
			const uint32_t *expected = op == V640_TCM_WRITE ? seg->stock + at : saved + offset;
			uint32_t address = seg->address + at * 4;
			v640_worker.count = 0;
			if (op != V640_TCM_SAVE) {
				for (unsigned j = 0; j < words; ++j)
					v640_worker_store(address + j * 4, expected[j]);
			}
			for (unsigned j = 0; j < words; ++j)
				v640_worker_add(address + j * 4);
			if (!v640_domain_run(r))
				return false;
			for (unsigned j = 0; j < words; ++j) {
				uint32_t value = v640_worker.items[(op == V640_TCM_SAVE ? 0 : words) + j].value;
				if (op == V640_TCM_SAVE) {
					saved[offset + j] = value;
					r->gmu_tcm.changed += value != seg->stock[at + j];
				} else if (value == expected[j]) {
					if (op == V640_TCM_WRITE)
						++r->gmu_tcm.verified;
					else
						++r->gmu_tcm.restored;
				} else {
					equal = false;
					if (!r->gmu_tcm.first_bad) {
						r->gmu_tcm.first_bad = address + j * 4;
						r->gmu_tcm.expected = expected[j];
						r->gmu_tcm.observed = value;
					}
				}
			}
			offset += words;
			at += words;
		}
	}
	return equal;
}

static bool
v640_gmu_tcm_trial(struct v640_smmu_report *r, enum v640_smmu_mode mode, uint64_t page, uint32_t cb)
{
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	static uint32_t saved[V640_GMU_TCM_WORDS];
	const uint32_t clk_state = V640_BIT_OFF | V640_BIT_ON;
	const uint32_t pll = arc_mmio(V640_GPLL_VOTE), cfg = arc_mmio(V640_CFG);
	const uint32_t cxo = arc_mmio(V640_CXO), branch = arc_mmio(V640_CX_GMU);
	if (pll == UINT32_MAX || cfg == UINT32_MAX || cxo == UINT32_MAX || branch == UINT32_MAX ||
	    (branch & clk_state) != V640_BIT_OFF || (arc_mmio(V640_CMD) & 3))
		return true;
	fb_reply("INFO", "enabling the measured 200 MHz GMU clock with CX held");
	v640_bits(&io, V640_GPLL_VOTE, V640_GPLL_GPU, V640_GPLL_GPU);
	if (!(arc_mmio(V640_GPLL_VOTE) & V640_GPLL_GPU) || !v640_root(&io, V640_RCG_200))
		goto restore_clock;
	v640_bits(&io, V640_CXO, 1, 1);
	v640_bits(&io, V640_CX_GMU, 1, 1);
	if (!v640_wait(&io, V640_CXO, V640_BIT_OFF, 0) || !v640_wait(&io, V640_CX_GMU, V640_BIT_OFF, 0))
		goto restore_clock;
	r->gmu_tcm.hz = v640_measure(&io, 0x18);
	if (r->gmu_tcm.hz < 196000000 || r->gmu_tcm.hz > 204000000)
		goto restore_clock;
	r->gmu_tcm.phase = 1;

	fb_reply("INFO", "checking CM3 reset and GMU bus status on the second CPU");
	if (!v640_tcm_idle(r)) {
		if (r->worker_status == V640_WORKER_TIMEOUT)
			return false;
		goto restore_clock;
	}
	r->gmu_tcm.phase = 2;
	fb_reply("INFO", "saving the five stock TCM ranges");
	if (!v640_tcm_transfer(r, saved, V640_TCM_SAVE) || !v640_tcm_idle(r)) {
		if (r->worker_status == V640_WORKER_TIMEOUT)
			return false;
		goto restore_clock;
	}
	r->gmu_tcm.phase = 3;

	fb_reply("INFO", "staging and reading back stock ITCM and DTCM words");
	bool written = v640_tcm_transfer(r, saved, V640_TCM_WRITE);
	if (r->worker_status == V640_WORKER_TIMEOUT || !v640_tcm_idle(r))
		return false;
	if (written)
		r->gmu_tcm.phase = 4;
	if (written && (mode == V640_SMMU_GMU_BOOT || mode == V640_SMMU_GMU_BW || mode == V640_SMMU_GPU_GX)) {
		v640_gmu_cold_trial(r, page, cb, mode);
		return false; /* Retain clocks, tables and backing until PSCI. */
	}
	fb_reply("INFO", "restoring the original TCM with CM3 still in reset");
	if (!v640_tcm_transfer(r, saved, V640_TCM_RESTORE) || !v640_tcm_idle(r))
		return false;
	if (written)
		r->gmu_tcm.phase = 5;

restore_clock:
	fb_reply("INFO", "restoring the GMU clock branch, source and PLL vote");
	v640_bits(&io, V640_CX_GMU, 1, branch);
	v640_bits(&io, V640_CXO, 1, cxo);
	if (!v640_wait(&io, V640_CX_GMU, clk_state, branch & clk_state) ||
	    !v640_wait(&io, V640_CXO, clk_state, cxo & clk_state) ||
	    !v640_wait(&io, V640_CMD, 1, 0) || !v640_root(&io, cfg))
		return false;
	v640_bits(&io, V640_GPLL_VOTE, V640_GPLL_GPU, pll);
	r->gmu_tcm.clock_restored = (arc_mmio(V640_GPLL_VOTE) & V640_GPLL_GPU) == (pll & V640_GPLL_GPU);
	return r->gmu_tcm.clock_restored;
}
