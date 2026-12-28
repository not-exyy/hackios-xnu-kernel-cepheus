/*
 * Cepheus read-only equivalent of Nabu mpss.c's SMEM inventory.
 * Included by drivers.c after board.h, log.h and pexpert.h.
 */
#include "kernel.h"
#include <vm/memory_types.h>
#include "smem.h"

static void
cepheus_wcn3990_probe(void)
{
	int32_t enabled = 0;
	if (!PE_parse_boot_argn("wcn3990_probe", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	const struct hakios_board *b = hakios_board();
	if (!b || !b->name || !b->soc || strcmp(b->name, "cepheus") || strcmp(b->soc, "sm8150") ||
	    b->ipc.smem != 0x86000000u || b->ipc.smem_size != 0x200000u) {
		hakios_say("wcn3990: unexpected board or SMEM layout, skipped\n");
		return;
	}
	vm_offset_t va = ml_io_map_unmappable(b->ipc.smem, b->ipc.smem_size, VM_WIMG_WCOMB);
	if (!va) {
		hakios_say("wcn3990: SMEM mapping failed\n");
		return;
	}
	const struct hakios_smem smem = { (const volatile uint8_t *)va, b->ipc.smem_size };
	static const uint16_t ids[] = { 428, 435, 478, 479, 480 };
	uint32_t sizes[5] = { 0 }, line = 0, bytes = 0;
	if (hakios_smem_partition(&smem, 0, 1, &line, &bytes) == 0) {
		hakios_say("wcn3990: APPS/MPSS partition missing or invalid\n");
	} else {
		for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
			(void)hakios_smem_item(&smem, 0, 1, ids[i], &sizes[i]);
		}
		hakios_say("wcn3990: APPS/MPSS %u bytes, SMP2P 428/435=%u/%u, GLINK 478/479/480=%u/%u/%u bytes\n",
		    bytes, sizes[0], sizes[1], sizes[2], sizes[3], sizes[4]);
	}
	ml_io_unmap(va, b->ipc.smem_size);
}
