#include "venus-session.h"
#include "venus-uc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
_Alignas(4096) static uint64_t table[2048];
_Alignas(4096) static uint8_t uc[VENUS_HFI_SHARED_BYTES];
static uint64_t fault;
static uint64_t phys(uintptr_t va)
{
	if (va >= (uintptr_t)table && va < (uintptr_t)table + sizeof(table))
		return 0x81000000ull + (va - (uintptr_t)table) * 2;
	assert(va >= (uintptr_t)uc && va < (uintptr_t)uc + sizeof(uc));
	if (fault && va == (uintptr_t)uc + sizeof(uc) - 4096) return fault;
	return 0x105000000ull + (va - (uintptr_t)uc) * 3;
}
int main(void)
{
	assert(!venus_uc_build(table, (void *)table, phys));
	assert(!venus_uc_build(table, uc + 1, phys));
	uint64_t bad[] = {1, 0x1000000000ull, 0x97601000, 0x81000000, 0x105000000ull};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		memset(table, 0, sizeof(table));
		fault = bad[i];
		assert(!venus_uc_build(table, uc, phys));
		assert(table[0] == 0);
	}
	fault = 0;
	memset(table, 0, sizeof(table));
	assert(venus_uc_build(table, uc, phys) == 768);
	assert(!venus_uc_build(table, uc, phys));
	unsigned valid = 0;
	for (unsigned i = 0; i < 2048; i++) valid += !!table[i];
	assert(valid == 771);
	for (uint32_t off = 0; off < sizeof(uc); off += 4096) {
		uint32_t addr = VENUS_IOVA_FIRST + off;
		uint64_t *p = table;
		for (unsigned shift = 30; shift > 12; shift -= 9) {
			uint64_t entry = p[(addr >> shift) & 511];
			unsigned i;
			for (i = 1; i < 4; i++)
				if (entry == (phys((uintptr_t)(table + i * 512)) | 3)) break;
			assert(i < 4);
			p = table + i * 512;
		}
		assert(p[(addr >> 12) & 511] == (phys((uintptr_t)(uc + off)) | 0x60000000000e43ull));
	}
	puts("Venus UC: 768 detached pages walked, 5 invalid PA cases rejected");
	return 0;
}
