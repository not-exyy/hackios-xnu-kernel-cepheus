/* SPDX-License-Identifier: APSL-2.0
 * A640 HFI descriptors and interrupt watermarks adapted from hfi_table_fill
 * in HakiOS vayu xnu/lines/ios27/files/bsd/dev/vayu_adreno.c, 60f6707.
 * Retain the firmware-mapped cepheus HFI IOVA and 16 KiB allocation.
 */
#ifndef HAKIOS_ADRENO640_VAYU_HFI_H
#define HAKIOS_ADRENO640_VAYU_HFI_H

struct a640_hfi_queue {
	uint32_t status, start, type, words, message_words, dropped;
	uint32_t rx_watermark, tx_watermark, rx_request, tx_request, read, write;
};
struct a640_hfi_table {
	uint32_t version, words, first_queue, queue_words, queues, active;
	struct a640_hfi_queue queue[17];
};
enum {
	A640_HFI_ADDRESS = 0x60006000, A640_HFI_BYTES = 16384, A640_HFI_QUEUE_BYTES = 4096,
	A640_HFI_QUEUE_OFFSET = (sizeof(struct a640_hfi_table) + 15u) & ~15u,
};
_Static_assert(sizeof(struct a640_hfi_queue) == 48, "A640 HFI queue header");
_Static_assert(sizeof(struct a640_hfi_table) == 840, "A640 HFI queue table");
_Static_assert(A640_HFI_QUEUE_OFFSET + 3 * A640_HFI_QUEUE_BYTES <= A640_HFI_BYTES,
    "A640 HFI queues fit their mapping");

static bool
a640_vayu_hfi_page(void *page, size_t bytes)
{
	if (!page || (uintptr_t)page % _Alignof(uint32_t) || bytes != A640_HFI_BYTES) return false;
	memset(page, 0, bytes);
	struct a640_hfi_table *table = page;
	table->words = sizeof(*table) / sizeof(uint32_t);
	table->first_queue = 6;
	table->queue_words = sizeof(struct a640_hfi_queue) / sizeof(uint32_t);
	table->queues = table->active = 3;
	static const uint32_t priority[] = { 10, 10, 40 };
	for (unsigned i = 0; i < 3; ++i) {
		struct a640_hfi_queue *queue = &table->queue[i];
		queue->start = A640_HFI_ADDRESS + A640_HFI_QUEUE_OFFSET + i * A640_HFI_QUEUE_BYTES;
		queue->type = i | priority[i] << 8;
		queue->words = A640_HFI_QUEUE_BYTES / sizeof(uint32_t);
		queue->rx_watermark = queue->tx_watermark = queue->rx_request = 1;
		queue->status = 1;
	}
	return true;
}
#endif
