#ifndef HAKIOS_ADRENO640_PARENT_H
#define HAKIOS_ADRENO640_PARENT_H
#include "ipc.h"

/* The GPU CX GDSC in cepheus' boot/dtbo has vdd_parent-supply -> cx.lvl
 * and an AOP QMP mailbox. Inspect the always-on descriptor only. On this SoC
 * the doorbell is APCS, not the IPCC of the A660 target. Do not send a
 * gpu_noc_wa request until the parent voltage vote is acquired. */
static void
adreno640_parent_status(void)
{
	const vm_size_t length = round_page(0x1000);
	vm_offset_t base = ml_io_map_unmappable(0x0c300000, length, VM_WIMG_IO);
	if (!base) {
		printf("adreno: could not map SM8150 AOP message RAM\n");
		return;
	}
	uint32_t magic = rd(base + QMP_MAGIC);
	uint32_t version = rd(base + QMP_VERSION);
	printf("adreno: AOP QMP at 0xc300000: magic %#x, version %u\n", magic, version);
	if (magic == QMP_MAGIC_VALUE && version == 1) {
		uint32_t box = rd(base + QMP_OUR_BOX);
		uint32_t bytes = rd(base + QMP_OUR_BOX_SIZE);
		printf("adreno: AOP link %#x ack %#x, AP link %#x ack %#x\n",
		    rd(base + QMP_THEIR_LINK), rd(base + QMP_THEIR_LINK_ACK),
		    rd(base + QMP_OUR_LINK), rd(base + QMP_OUR_LINK_ACK));
		printf("adreno: AOP channel %#x ack %#x, AP channel %#x ack %#x, AP box %#x/%u\n",
		    rd(base + QMP_THEIR_CHANNEL), rd(base + QMP_THEIR_CHANNEL_ACK),
		    rd(base + QMP_OUR_CHANNEL), rd(base + QMP_OUR_CHANNEL_ACK), box, bytes);
		if (qmp_box_usable(box, bytes, 0x1000)) {
			printf("adreno: AOP AP mailbox pending length %u\n", rd(base + box));
		}
	}
	ml_io_unmap(base, length);
	printf("adreno: CX parent cx.lvl: no inherited AP active/sleep vote handoff; GPUCC access deferred\n");
}
/* QMP descriptor protocol: Linux v6.12 drivers/soc/qcom/qcom_aoss.c and
 * cepheus-p-oss drivers/mailbox/msm_qmp.c. Doorbell address/mask: installed
 * cepheus v2 DT, qcom,ipc@17c0000c. Use only AP-owned descriptor words. */
extern lck_mtx_t hakios_aop_mailbox_lock;

static void
adreno640_qmp_kick(vm_offset_t doorbell)
{
	hakios_barrier();
	wr(doorbell, 1);
}

static bool
adreno640_qmp_wait(vm_offset_t word, uint32_t state)
{
	for (unsigned i = 0; i < 1000; i++) {
		if (rd(word) == state) {
			return true;
		}
		sleep_ms(1);
	}
	return rd(word) == state;
}

static void
adreno640_qmp_link(void)
{
	const vm_size_t length = round_page(0x1000);
	vm_offset_t base = ml_io_map_unmappable(0x0c300000, length, VM_WIMG_IO);
	if (!base) {
		printf("adreno: QMP negotiation: cannot map message RAM\n");
		return;
	}
	vm_offset_t apcs = ml_io_map_unmappable(0x17c00000, PAGE_SIZE, VM_WIMG_IO);
	if (!apcs) {
		printf("adreno: QMP negotiation: cannot map APCS doorbell\n");
		ml_io_unmap(base, length);
		return;
	}
	vm_offset_t bell = apcs + 0x0c;
	lck_mtx_lock(&hakios_aop_mailbox_lock);
	if (rd(base + QMP_MAGIC) != QMP_MAGIC_VALUE || rd(base + QMP_VERSION) != 1) {
		printf("adreno: QMP negotiation: unrecognized descriptor\n");
		goto done;
	}
	uint32_t tx = rd(base + QMP_OUR_BOX), rx = rd(base + QMP_THEIR_BOX);
	if (!qmp_box_usable(tx, rd(base + QMP_OUR_BOX_SIZE), 0x1000) ||
	    !qmp_box_usable(rx, rd(base + QMP_THEIR_BOX_SIZE), 0x1000) ||
	    rd(base + tx) || rd(base + rx) ||
	    rd(base + QMP_THEIR_LINK) != QMP_UP || rd(base + QMP_THEIR_LINK_ACK) != QMP_DOWN ||
	    rd(base + QMP_OUR_LINK) != QMP_DOWN || rd(base + QMP_OUR_LINK_ACK) != QMP_DOWN ||
	    rd(base + QMP_THEIR_CHANNEL) != QMP_DOWN || rd(base + QMP_THEIR_CHANNEL_ACK) != QMP_DOWN ||
	    rd(base + QMP_OUR_CHANNEL) != QMP_DOWN || rd(base + QMP_OUR_CHANNEL_ACK) != QMP_DOWN) {
		printf("adreno: QMP negotiation: descriptor busy or invalid, TX %#x RX %#x\n", tx, rx);
		goto done;
	}
	const char *outcome = "link ack timeout";
	wr(base + QMP_THEIR_LINK_ACK, QMP_UP);
	wr(base + QMP_OUR_LINK, QMP_UP);
	adreno640_qmp_kick(bell);
	if (adreno640_qmp_wait(base + QMP_OUR_LINK_ACK, QMP_UP)) {
		wr(base + QMP_OUR_CHANNEL, QMP_UP);
		adreno640_qmp_kick(bell);
		outcome = "remote channel timeout";
		if (adreno640_qmp_wait(base + QMP_THEIR_CHANNEL, QMP_UP)) {
			wr(base + QMP_THEIR_CHANNEL_ACK, QMP_UP);
			adreno640_qmp_kick(bell);
			outcome = adreno640_qmp_wait(base + QMP_OUR_CHANNEL_ACK, QMP_UP) ?
			    "acknowledged" : "channel ack timeout";
		}
	}
	printf("adreno: QMP negotiation: %s, AP link ack %#x channel ack %#x, no payload sent\n",
	    outcome, rd(base + QMP_OUR_LINK_ACK), rd(base + QMP_OUR_CHANNEL_ACK));
	wr(base + QMP_OUR_CHANNEL, QMP_DOWN);
	adreno640_qmp_kick(bell);
	if (adreno640_qmp_wait(base + QMP_THEIR_CHANNEL, QMP_DOWN)) {
		wr(base + QMP_THEIR_CHANNEL_ACK, QMP_DOWN);
	}
	wr(base + QMP_OUR_LINK, QMP_DOWN);
	wr(base + QMP_THEIR_LINK_ACK, QMP_DOWN);
	adreno640_qmp_kick(bell);
	bool down = adreno640_qmp_wait(base + QMP_OUR_LINK_ACK, QMP_DOWN);
	if (rd(base + QMP_THEIR_CHANNEL) == QMP_DOWN && rd(base + QMP_THEIR_CHANNEL_ACK) == QMP_UP) {
		wr(base + QMP_THEIR_CHANNEL_ACK, QMP_DOWN);
		adreno640_qmp_kick(bell);
	}
	printf("adreno: QMP close: AP link ack %#x, AP channel ack %#x, remote channel %#x ack %#x, link down %u\n",
	    rd(base + QMP_OUR_LINK_ACK), rd(base + QMP_OUR_CHANNEL_ACK),
	    rd(base + QMP_THEIR_CHANNEL), rd(base + QMP_THEIR_CHANNEL_ACK), (unsigned)down);
done:
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	ml_io_unmap(apcs, PAGE_SIZE);
	ml_io_unmap(base, length);
}
#endif
