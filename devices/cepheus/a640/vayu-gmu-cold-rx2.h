/* SPDX-License-Identifier: APSL-2.0
 * Legacy SM8150 cold-start sequence from the stock KGSL behaviour and the
 * cepheus 16.5 driver's measured register sequence. GPU PDC/RSCC tables only:
 * the host never issues a sleep/wake request during this cold attempt.
 */
#define HAKIOS_CMD_DB_FREESTANDING
#include "cmd_db.h"
#include "adreno640_hfi_plan.h"

enum {
	V640_GMU_RSCC_STATUS = 0x02c8d010, V640_GMU_RSCC_REQ = 0x02c8ec1c,
	V640_GMU_PDC_ENABLE = 0x0b294500,
	V640_GMU_GPU_AXI = V640_GCC + 0x71154,
	V640_GMU_HFI_VERSION = 0x02c7e604, V640_GMU_HFI_INIT = 0x02c7e618,
	V640_GMU_HFI_NOTIFY = 0x02c7e650, V640_GMU_HFI_IRQ = 0x02c7e648,
	V640_GMU_HFI_CLEAR = 0x02c7e644, V640_GMU_AO_IRQ = 0x02c8ec14,
};
struct v640_boot_word { uint32_t address, value, mask; };
#define V640_BOOT_WORD(reg, value) { (reg), (value), UINT32_MAX }
#define V640_BOOT_BITS(reg, value, mask) { (reg), (value), (mask) }

/* Values from the legacy configuration observed on cepheus. */
static const struct v640_boot_word v640_rsc_words[] = {
	{ V640_GMU_RSCC_STATUS, 1u << 24, (1u << 24) | (1u << 16) },
	V640_BOOT_WORD(0x02c8d02c, 1),
	/* Hidden TCS programming follows KGSL. The SM8150 cold fixture
	 * does not expose a faithful readback of these words (ADDR0 reads
	 * 0x82204514 after writing 0). Validate the readable program, controls
	 * and idle handshakes separately, and preserve the raw window in the report.
	 */
	{ 0x02c8d038, 0, 0 }, { 0x02c8d034, 0, 0 },
	{ 0x02c8d040, 0, 0 }, { 0x02c8d03c, 0, 0 },
	{ 0x02c8d048, 0x80000000u, 0 }, { 0x02c8d044, 0, 0 },
	V640_BOOT_WORD(0x02c8d400, 0), V640_BOOT_WORD(0x02c8d020, 0x4520),
	V640_BOOT_WORD(0x02c8d024, 0x4510), V640_BOOT_WORD(0x02c8d028, 0x4514),
	V640_BOOT_WORD(0x02c8d600, 0xa7a506a0u), V640_BOOT_WORD(0x02c8d604, 0xa1e6a6e7u),
	V640_BOOT_WORD(0x02c8d608, 0xa2e081e1u), V640_BOOT_WORD(0x02c8d60c, 0xe9a982e2u),
	V640_BOOT_WORD(0x02c8d610, 0x0020e8a8),
};
/* The fixed MSGID length bit is sent as specified. GPU PDC reads it back
 * as zero; validate every other bit, including WRITE and RESP_REQ.
 */
#define V640_PDC_VOTE(base, address, level) { (base), 0x10108, UINT32_MAX & ~8u }, \
	V640_BOOT_WORD((base) + 4, (address)), V640_BOOT_WORD((base) + 8, (level))
static const struct v640_boot_word v640_pdc_words[] = {
	V640_BOOT_WORD(0x0b490000, 0xfebea1e1u), V640_BOOT_WORD(0x0b490004, 0xa5a4a3a2u),
	V640_BOOT_WORD(0x0b490008, 0x8382a6e0u), V640_BOOT_WORD(0x0b49000c, 0xbce3e284u),
	V640_BOOT_WORD(0x0b490010, 0x002081fc),
	V640_BOOT_WORD(0x0b2955c8, 0), V640_BOOT_WORD(0x0b2955d0, 0),
	V640_BOOT_WORD(0x0b295758, 0), V640_BOOT_WORD(0x0b295760, 0),
	V640_PDC_VOTE(0x0b2955d4, 0x30010, 1), V640_PDC_VOTE(0x0b295764, 0x30010, 2),
	V640_PDC_VOTE(0x0b2955e4, 0x30000, 0), V640_PDC_VOTE(0x0b295774, 0x30000, 3),
	V640_PDC_VOTE(0x0b2955f4, 0x30090, 0), V640_PDC_VOTE(0x0b295784, 0x30090, 3),
	V640_BOOT_WORD(0x0b2955cc, 7), V640_BOOT_WORD(0x0b29575c, 7),
	V640_BOOT_WORD(0x0b294520, 0),
};
#undef V640_PDC_VOTE

static const struct v640_boot_word v640_host_words[] = {
	V640_BOOT_WORD(V640_GMU_FIRMWARE_RESULT, 0), V640_BOOT_WORD(0x02c7e004, 2),
	V640_BOOT_WORD(0x02c7e614, A640_HFI_ADDRESS), V640_BOOT_WORD(0x02c7e610, 1),
	V640_BOOT_WORD(0x02c8ec44, 0x80a008a0u), V640_BOOT_WORD(0x02c7e0b4, 0x4052),
	V640_BOOT_WORD(0x02c7e608, 0x06040100), V640_BOOT_WORD(0x02c7e400, V640_GMU_LOG | 3),
	V640_BOOT_WORD(0x02c7d03c, 1), V640_BOOT_WORD(0x02c7d000, 1), V640_BOOT_WORD(0x02c7d004, 1),
	V640_BOOT_WORD(0x02c7e300, 0x09c40400), V640_BOOT_WORD(0x02c7e008, 0),
};

#define V640_ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

static bool
v640_boot_read(struct v640_smmu_report *r, const struct v640_boot_word *words, unsigned n)
{
	v640_worker.count = 0;
	for (unsigned i = 0; i < n; ++i)
		v640_worker_add(words[i].address);
	return v640_domain_run(r);
}

static bool
v640_boot_match(struct v640_smmu_report *r, const struct v640_boot_word *words, unsigned n)
{
	if (!v640_boot_read(r, words, n))
		return false;
	for (unsigned i = 0; i < n; ++i) {
		const uint32_t value = v640_worker.items[i].value;
		if (words[i].mask && (((value ^ words[i].value) & words[i].mask) || value == UINT32_MAX)) {
			r->gmu_boot.mismatch_register = words[i].address;
			r->gmu_boot.expected = words[i].value;
			r->gmu_boot.observed = value;
			return false;
		}
	}
	return true;
}

static bool
v640_boot_write(struct v640_smmu_report *r, const struct v640_boot_word *words, unsigned n)
{
	v640_worker.count = 0;
	for (unsigned i = 0; i < n; ++i)
		v640_worker_store(words[i].address, words[i].value);
	return v640_domain_run(r) && v640_boot_match(r, words, n);
}

struct v640_hfi_bw {
	uint32_t header, levels, cnoc_commands, ddr_commands, cnoc_wait, ddr_wait;
	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
};
_Static_assert(sizeof(struct v640_hfi_bw) == 160 * sizeof(uint32_t), "legacy A640 BW_TABLE ABI");

static bool
v640_boot_cmd_db(struct v640_smmu_report *r, struct hfi_perf_table *perf, struct v640_hfi_bw *bw)
{
	const uint32_t pa = arc_mmio(0x0c3f000c), size = arc_mmio(0x0c3f0010);
	r->gmu_boot.cmd_db = pa;
	if (pa < 0x85f20000 || pa % _Alignof(struct cmd_db_header) || size < sizeof(struct cmd_db_header) ||
	    (uint64_t)pa + size > 0x85f40000)
		return false;
	const struct cmd_db_header *db = (const void *)(uintptr_t)pa;
	if (!hakios_cmd_db_valid(db))
		return false;
	for (unsigned i = 0; i < CMD_DB_SLAVES; ++i) {
		if (db->slave[i].id == CMD_DB_ARC && db->slave[i].header_offset % _Alignof(struct cmd_db_entry))
			return false;
	}
	static const char *const names[] = { "gfx.lvl", "cx.lvl", "mx.lvl", "xo.lvl" };
	static const uint32_t address[] = { 0x30050, 0x30000, 0x30010, 0x30090 };
	struct a640_arc_rail rails[A640_ARC_COUNT] = { 0 };
	for (unsigned i = 0; i < V640_ARRAY_COUNT(names); ++i) {
		unsigned slave, len;
		const struct cmd_db_entry *entry = hakios_cmd_db_find(db, size, names[i], CMD_DB_ARC, &slave);
		r->gmu_boot.rails[i] = entry ? entry->address : 0;
		if (!entry || entry->address != address[i])
			return false;
		if (i == A640_ARC_COUNT)
			continue;
		const uint8_t *data = hakios_cmd_db_data(db, size, slave, entry, &len);
		if (!data || len % 2 || len > 2 * V640_ARRAY_COUNT(rails[i].levels))
			return false;
		for (unsigned j = 0; j < len / 2; ++j) {
			uint16_t value = (uint16_t)data[2 * j] | ((uint16_t)data[2 * j + 1] << 8);
			if (j && !value)
				break;
			rails[i].levels[rails[i].count++] = value;
		}
	}
	if (!adreno640_build_perf(rails, perf))
		return false;
	if (!bw)
		return true;
	const char *const bcm[] = { "SH0", "MC0", "ACV", "CN0" };
	const uint32_t expected_bcm[] = { 0x5003c, 0x50000, 0x5000c, 0x500a8 };
	for (unsigned i = 0; i < V640_ARRAY_COUNT(bcm); ++i) {
		const struct cmd_db_entry *entry = hakios_cmd_db_find(db, size, bcm[i], CMD_DB_BCM, NULL);
		r->gmu_bw.resources[i] = entry ? entry->address : 0;
		if (!entry || entry->address != expected_bcm[i])
			return false;
	}
	/* Single legacy vote level from the cepheus donor. Publishing the
	 * table does not select a GPU level or request ownership of GX.
	 */
	*bw = (struct v640_hfi_bw) {
		.levels = 1, .cnoc_commands = 1, .ddr_commands = 3, .cnoc_wait = 1, .ddr_wait = 7,
		.cnoc_address = { expected_bcm[3] }, .cnoc_data = { { 0x40000000 }, { 0x60000001 } },
		.ddr_address = { expected_bcm[0], expected_bcm[1], expected_bcm[2] },
		.ddr_data = { { 0x40000000, 0x40000000, 0x40000000 } },
	};
	return true;
}

static bool
v640_boot_power_tables(struct v640_smmu_report *r)
{
	static const struct v640_boot_word state[] = {
		{ V640_GMU_RSCC_STATUS, 0, 1u << 16 },
		V640_BOOT_WORD(V640_GMU_RSCC_REQ, 0), V640_BOOT_WORD(V640_GMU_RSCC_BUSY, 0),
		V640_BOOT_WORD(0x0b2955c8, 0), V640_BOOT_WORD(0x0b295758, 0),
	};
	static const struct v640_boot_word enable = { V640_GMU_PDC_ENABLE, 0x80000001u, 0x80000001u };
	static const struct v640_boot_word retention = V640_BOOT_WORD(0x02c7e730, 1);
	if (!v640_boot_match(r, state, V640_ARRAY_COUNT(state)))
		return false;
	r->gmu_boot.rscc_status = v640_worker.items[0].value;
	if (!v640_boot_read(r, &enable, 1) || v640_worker.items[0].value == UINT32_MAX)
		return false;
	r->gmu_boot.pdc_before = v640_worker.items[0].value;
	bool inherited = v640_boot_match(r, v640_rsc_words, V640_ARRAY_COUNT(v640_rsc_words)) &&
	    v640_boot_match(r, v640_pdc_words, V640_ARRAY_COUNT(v640_pdc_words)) &&
	    (r->gmu_boot.pdc_before & enable.mask) == enable.value;
	if (r->worker_status != V640_WORKER_OK || (!inherited && (r->gmu_boot.pdc_before & 1)))
		return false;
	if (!v640_boot_write(r, &retention, 1))
		return false;
	if (!inherited) {
		/* Program only the idle, disabled GPU sequencer. Arm it after verifying
		 * both tables. The TCS3 words are a recipe, not an executed request.
		 */
		r->gmu_boot.pdc_programmed = 1;
		if (!v640_boot_write(r, v640_rsc_words, V640_ARRAY_COUNT(v640_rsc_words)) ||
		    !v640_boot_write(r, v640_pdc_words, V640_ARRAY_COUNT(v640_pdc_words)) ||
		    !v640_boot_write(r, &enable, 1))
			return false;
	}
	v640_worker.count = 0;
	for (unsigned i = 0; i < 6; ++i)
		v640_worker_add(0x02c8d034 + 4 * i);
	if (!v640_domain_run(r))
		return false;
	for (unsigned i = 0; i < 6; ++i)
		r->gmu_boot.rscc_hidden[i] = v640_worker.items[i].value;
	r->gmu_boot.mismatch_register = r->gmu_boot.expected = r->gmu_boot.observed = 0;
	return v640_boot_match(r, state, V640_ARRAY_COUNT(state));
}

static bool
v640_boot_sample(struct v640_smmu_report *r, uint32_t cb)
{
	const struct v640_boot_word words[] = {
		V640_BOOT_WORD(V640_GMU_FIRMWARE_RESULT, 0), V640_BOOT_WORD(V640_GMU_HFI_STATUS, 0),
		V640_BOOT_WORD(V640_GMU_HFI_VERSION, 0), V640_BOOT_WORD(V640_GMU_HFI_IRQ, 0),
		V640_BOOT_WORD(cb + SMMU_CB_FSR, 0), V640_BOOT_WORD(V640_KGSL_SMMU + SMMU_SGFSR, 0),
		V640_BOOT_WORD(V640_GMU_RESET, 0), V640_BOOT_WORD(V640_GMU_AO_IRQ, 0),
	};
	if (!v640_boot_read(r, words, V640_ARRAY_COUNT(words)))
		return false;
	r->gmu_boot.fw = v640_worker.items[0].value;
	r->gmu_boot.hfi = v640_worker.items[1].value;
	r->gmu_boot.version = v640_worker.items[2].value;
	r->gmu_boot.irq = v640_worker.items[3].value;
	r->gmu_boot.fsr = v640_worker.items[4].value;
	r->gmu_boot.gfsr = v640_worker.items[5].value;
	r->gmu_boot.cm3_reset = v640_worker.items[6].value;
	r->gmu_boot.ao_irq = v640_worker.items[7].value;
	return !(r->gmu_boot.fsr & SMMU_FSR_ALL) && !r->gmu_boot.gfsr &&
	    r->gmu_boot.fw != UINT32_MAX && r->gmu_boot.hfi != UINT32_MAX && r->gmu_boot.irq != UINT32_MAX;
}

static bool
v640_boot_wait(struct v640_smmu_report *r, uint32_t cb, bool hfi)
{
	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0) / 10;
	do {
		if (!v640_boot_sample(r, cb) || r->gmu_boot.cm3_reset != 0)
			return false;
		if (r->gmu_boot.fw == 0xbabefaceu && (!hfi || (r->gmu_boot.hfi & 1)))
			return true;
		v640_rx_delay(100);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);
	return false;
}

struct v640_hfi_reply { uint32_t ack, echo, verdict, msg_write; };

static bool
v640_boot_send(struct v640_smmu_report *r, uint32_t cb, struct v640_gmu_memory *m,
    const uint32_t *words, unsigned count, struct v640_hfi_reply *reply)
{
	const uint64_t hfi = (uintptr_t)m->hfi;
	volatile struct a640_hfi_table *table = (volatile void *)m->hfi;
	uint32_t *cmd = (void *)(m->hfi + A640_HFI_QUEUE_OFFSET);
	uint32_t *msg = cmd + 1024;
	if (!count || count > 160 || !v640_boot_sample(r, cb) || (r->gmu_boot.irq & 1) ||
	    r->gmu_boot.fw != 0xbabefaceu || !(r->gmu_boot.hfi & 1) || r->gmu_boot.version != 0x20000001)
		return false;
	flush_dcache(hfi, hfi + A640_HFI_QUEUE_OFFSET);
	for (unsigned i = 0; i < 2; ++i) {
		const volatile struct a640_hfi_queue *q = &table->queue[i];
		if (q->status != 1 || q->start != A640_HFI_ADDRESS + A640_HFI_QUEUE_OFFSET + i * A640_HFI_QUEUE_BYTES ||
		    q->words != 1024 || q->read != q->write || q->write >= 1024 || (q->write & 3))
			return false;
	}
	const unsigned write = table->queue[0].write, read = table->queue[1].read;
	const unsigned padded = (count + 3) & ~3u;
	for (unsigned i = 0; i < padded; ++i)
		cmd[(write + i) % 1024] = i < count ? words[i] : 0xfafafafa;
	const unsigned end_write = (write + padded) % 1024;
	clean_dcache((uintptr_t)cmd, (uintptr_t)(cmd + 1024));
	table->queue[0].write = end_write;
	clean_dcache((uintptr_t)&table->queue[0].write, (uintptr_t)&table->queue[0].write + 4);
	v640_worker.count = 0;
	v640_worker_store(V640_GMU_HFI_NOTIFY, 1);
	if (!v640_domain_run(r))
		return false;
	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0) / 10;
	do {
		if (!v640_boot_sample(r, cb) || r->gmu_boot.version != 0x20000001 || r->gmu_boot.cm3_reset)
			return false;
		if (r->gmu_boot.irq & 1) {
			flush_dcache(hfi, hfi + A640_HFI_QUEUE_OFFSET);
			const uint32_t end = table->queue[1].write;
			reply->msg_write = end;
			const uint32_t available = (end + 1024 - read) % 1024;
			if (table->queue[1].read != read || end >= 1024 || available < 4 || available > 20 || (end & 3))
				return false;
			flush_dcache((uintptr_t)msg, (uintptr_t)(msg + 1024));
			reply->ack = msg[read];
			reply->echo = msg[(read + 1) % 1024];
			reply->verdict = msg[(read + 2) % 1024];
			const unsigned length = (reply->ack >> 8) & 0xff;
			if (((reply->ack >> 16) & 0xf) != 1 || ((reply->ack ^ words[0]) & 0xff) || length < 3 || length > 19 ||
			    ((length + 3) & ~3u) != available || reply->echo != words[0] || reply->verdict)
				return false;
			table->queue[1].read = end;
			clean_dcache((uintptr_t)&table->queue[1].read, (uintptr_t)&table->queue[1].read + 4);
			v640_worker.count = 0;
			v640_worker_store(V640_GMU_HFI_CLEAR, 1);
			return v640_domain_run(r);
		}
		v640_rx_delay(100);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);
	return false;
}

#include "vayu-gpu-gx-rx2.h"

static void
v640_gmu_cold_trial(struct v640_smmu_report *r, uint64_t page, uint32_t cb, enum v640_smmu_mode mode)
{
	const bool send_bw = mode == V640_SMMU_GMU_BW || mode == V640_SMMU_GPU_GX;
	static const struct a640_vayu_clock_io io = { v640_rx_read, v640_rx_write, v640_rx_delay };
	struct hfi_perf_table perf;
	struct v640_hfi_bw bw;
	const struct v640_boot_word idle[] = {
		{ 0x02c8dd18, 1, 1 }, { 0x02c8dfb8, 1, 1 }, { 0x02c8e258, 1, 1 }, { 0x02c8e4f8, 1, 1 },
	};
	const struct v640_boot_word release = { V640_GMU_RESET, 0, 1 }, reset = { V640_GMU_RESET, 1, 1 };
	const struct v640_boot_word rpmh = { 0x02c7e3a0, 0, 0xf11 };
	r->gmu_boot.phase = 1;
	fb_reply("INFO", "checking live command DB and GPU DDR AXI clock");
	if (!v640_boot_cmd_db(r, &perf, send_bw ? &bw : NULL) || arc_mmio(V640_GMU_GPU_AXI) == UINT32_MAX)
		return;
	v640_bits(&io, V640_GMU_GPU_AXI, 1, 1);
	if (!v640_wait(&io, V640_GMU_GPU_AXI, V640_BIT_OFF | 1, 1))
		return;
	r->gmu_boot.ddr_axi = arc_mmio(V640_GMU_GPU_AXI);
	if (!v640_boot_match(r, idle, V640_ARRAY_COUNT(idle)))
		return;
	r->gmu_boot.phase = 2;

	fb_reply("INFO", "verifying the cold GMU RSCC and GPU PDC configuration");
	if (!v640_boot_power_tables(r))
		return;
	r->gmu_boot.phase = 3;
	fb_reply("INFO", "publishing the legacy firmware and HFI configuration");
	if (!v640_boot_write(r, v640_host_words, V640_ARRAY_COUNT(v640_host_words)) ||
	    !v640_boot_read(r, &rpmh, 1) || v640_worker.items[0].value == UINT32_MAX)
		return;
	struct v640_boot_word rpmh_on = rpmh;
	rpmh_on.value = v640_worker.items[0].value | rpmh.mask;
	if (!v640_boot_write(r, &rpmh_on, 1) || !v640_boot_sample(r, cb) || r->gmu_boot.cm3_reset != 1 ||
	    r->gmu_boot.fw || (r->gmu_boot.hfi & 1) || r->gmu_boot.irq)
		return;
	r->gmu_boot.phase = 4;
	fb_reply("INFO", "releasing CM3 reset and waiting for the legacy boot marker");
	if (!v640_boot_write(r, &release, 1) || !v640_boot_wait(r, cb, false))
		goto stop;
	r->gmu_boot.phase = 5;

	fb_reply("INFO", "initializing HFI queues");
	v640_worker.count = 0;
	v640_worker_store(V640_GMU_HFI_INIT, 1);
	if (!v640_domain_run(r) || !v640_boot_wait(r, cb, true) || r->gmu_boot.version != 0x20000001)
		goto stop;
	r->gmu_boot.phase = 6;
	struct v640_gmu_memory *memory = (void *)(uintptr_t)page;
	uint32_t words[160];
	struct v640_hfi_reply reply = { 0 };
	fb_reply("INFO", "sending the first PERF_TABLE and checking its ACK");
	r->gmu_boot.phase = 7;
	r->gmu_boot.request = perf.header = 0x00103b04;
	memcpy(words, &perf, sizeof(perf));
	bool perf_accepted = v640_boot_send(r, cb, memory, words, sizeof(perf) / 4, &reply);
	r->gmu_boot.ack = reply.ack;
	r->gmu_boot.echo = reply.echo;
	r->gmu_boot.verdict = reply.verdict;
	r->gmu_boot.msg_write = reply.msg_write;
	if (!perf_accepted)
		goto stop;
	r->gmu_boot.phase = 8;
	if (send_bw) {
		fb_reply("INFO", "sending the cepheus BW_TABLE and checking its ACK");
		r->gmu_bw.phase = 1;
		r->gmu_bw.request = bw.header = 0x0020a003;
		memcpy(words, &bw, sizeof(bw));
		memset(&reply, 0, sizeof(reply));
		if (v640_boot_send(r, cb, memory, words, sizeof(bw) / 4, &reply))
			r->gmu_bw.phase = 2;
		r->gmu_bw.ack = reply.ack;
		r->gmu_bw.echo = reply.echo;
		r->gmu_bw.verdict = reply.verdict;
		r->gmu_bw.msg_write = reply.msg_write;
	}
	if (mode == V640_SMMU_GPU_GX && r->gmu_bw.phase == 2)
		v640_gx_trial(r, cb, memory);

stop:
	/* The RAM boot ends through PSCI. Even a checked CM3 reset does not
	 * establish that every outstanding transaction has drained.
	 */
	if (r->worker_status == V640_WORKER_OK && (!r->gpu_gx.oob_sent || r->gpu_gx.off_confirmed))
		r->gmu_boot.reset_confirmed = v640_boot_write(r, &reset, 1);
}
#undef V640_BOOT_WORD
#undef V640_BOOT_BITS
#undef V640_ARRAY_COUNT
