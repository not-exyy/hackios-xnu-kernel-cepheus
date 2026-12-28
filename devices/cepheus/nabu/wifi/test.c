#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>

static int arg, maps, unmaps;
static bool fail;
static char logbuf[256];
static uint8_t bytes[0x200000], copy[sizeof(bytes)];
static struct hakios_board {
	const char *name, *soc;
	struct { uint32_t smem, smem_size; } ipc;
} board = { "cepheus", "sm8150", { 0x86000000, sizeof(bytes) } };
#define hakios_board() (&board)
#define hakios_say(...) snprintf(logbuf, sizeof(logbuf), __VA_ARGS__)
#define VM_WIMG_WCOMB 7
static bool PE_parse_boot_argn(const char *s, int32_t *p, size_t n) {
	assert(!strcmp(s, "wcn3990_probe") && n == sizeof(*p));
	*p = arg;
	return arg != 0;
}
#include "wcn3990_probe.h"
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned flags) {
	assert(phys == 0x86000000 && size == sizeof(bytes) && flags == VM_WIMG_WCOMB);
	maps++;
	return fail ? 0 : (uintptr_t)bytes;
}
void ml_io_unmap(vm_offset_t p, vm_size_t size) {
	assert(p == (uintptr_t)bytes && size == sizeof(bytes));
	unmaps++;
}
int main(void) {
	cepheus_wcn3990_probe();
	arg = 2;
	cepheus_wcn3990_probe();
	arg = 1;
	board.name = "nabu";
	cepheus_wcn3990_probe();
	board.name = "cepheus";
	board.ipc.smem = 0x80900000;
	cepheus_wcn3990_probe();
	assert(maps == 0);
	board.ipc.smem = 0x86000000;
	fail = true;
	cepheus_wcn3990_probe();
	assert(maps == 1 && !unmaps && strstr(logbuf, "mapping failed"));
	fail = false;
	cepheus_wcn3990_probe();
	assert(unmaps == 1 && strstr(logbuf, "missing or invalid"));
	struct smem_table table = { {36,84,79,67}, 1, 1, {0} };
	struct smem_table_entry part = { .offset=0x1000, .size=4096, .host1=1, .cacheline=64 };
	struct smem_partition hdr = { {36,80,82,84}, 0, 1, 4096, sizeof(hdr), 4096, {0} };
	uint8_t *toc = bytes + sizeof(bytes) - SMEM_TABLE_SIZE;
	memcpy(toc, &table, sizeof(table));
	memcpy(toc + sizeof(table), &part, sizeof(part));
	uint16_t ids[] = {428,435,478,479,480};
	for (unsigned i=0; i<5; i++) {
		struct smem_entry item = { .canary=SMEM_CANARY, .item=ids[i], .size=8*(i+1) };
		memcpy(bytes + part.offset + hdr.free_uncached, &item, sizeof(item));
		hdr.free_uncached += sizeof(item) + item.size;
	}
	memcpy(bytes + part.offset, &hdr, sizeof(hdr));
	memcpy(copy, bytes, sizeof(bytes));
	cepheus_wcn3990_probe();
	assert(unmaps == 2 && strstr(logbuf, "428/435=8/16, GLINK 478/479/480=24/32/40"));
	assert(!memcmp(copy, bytes, sizeof(bytes)));
	bytes[part.offset + sizeof(hdr)] = 0;
	cepheus_wcn3990_probe();
	assert(unmaps == 3 && strstr(logbuf, "428/435=0/0, GLINK 478/479/480=0/0/0"));
	puts("WCN3990 SMEM tests passed");
}
