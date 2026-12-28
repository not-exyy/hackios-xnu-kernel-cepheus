/* Validate the CP descriptor set and failure paths without hardware. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "venus-session.h"
#include "venus-uc.h"
typedef uintptr_t vm_offset_t;
struct venus_cp_lease { vm_offset_t table; uint64_t table_pa, data_pa; bool uncertain; };
struct venus_smmu_token { uint64_t generation; uint32_t bank, slot; };
static struct mapping { bool active; struct venus_smmu_token *owner; } venus_np, venus_map;
static bool leaving, locked, assigned, fail_release;
static int darwin_smmu_lock;
static uint64_t *image;
static struct venus_smmu_token ns = { 1, 4, 6 };
#define say(...) ((void)0)
static void lck_mtx_lock(int *p) { assert(p == &darwin_smmu_lock && !locked); locked = true; }
static void lck_mtx_unlock(int *p) { assert(p == &darwin_smmu_lock && locked); locked = false; }
static uint64_t venus_smmu_pa(vm_offset_t va) { return 0x120000000ull + va - (uintptr_t)image; }
static bool venus_smmu_confirm(struct venus_smmu_token *t) { return t == &ns && !locked; }
static bool venus_smmu_owned(struct mapping *m, struct venus_smmu_token *t) { return locked && m->owner == t; }
static bool venus_smmu_healthy(struct mapping *m) { return m->active; }
static bool venus_smmu_install(struct mapping *m, struct venus_smmu_token *t, uint64_t root)
{
	assert(m == &venus_np && locked && assigned && root == 0x120000000ull && !m->active);
	*t = (struct venus_smmu_token){2, 5, 7};
	m->owner = t; m->active = true;
	return true;
}
static bool venus_smmu_restore(struct mapping *m, struct venus_smmu_token *t)
{
	assert(m->owner == t && locked && assigned);
	if (fail_release) return false;
	m->owner = NULL; m->active = false; t->generation = 0;
	return true;
}
static bool venus_cp_alloc(struct venus_cp_lease *l)
{
	assert(!assigned && !locked);
	*l = (struct venus_cp_lease){(uintptr_t)image, 0x120000000ull, 0x140000000ull, false};
	memset(image,0,16384);
	return true;
}
static bool venus_cp_assign(struct venus_cp_lease *l) { assert(!locked && !l->uncertain); assigned = true; return true; }
static bool venus_cp_free(struct venus_cp_lease *l)
{
	assert(!locked && !l->uncertain && !venus_np.owner);
	assigned = false;
	return true;
}
#include "venus-cp.h"
int main(void)
{
	(void)venus_uc_build;
	image = aligned_alloc(16384,16384);
	assert(image);
	struct venus_cp_lease *l = &venus_persist;
	venus_map = (struct mapping){true,&ns};
	assert(venus_cp_open(&ns) && !locked && assigned);
	assert(!venus_cp_open(&ns));
	assert(image[0] == 0x120001003ull && image[520] == 0x120002003ull);
	for (unsigned i = 0; i < 2048; i++) {
		if (i >= 1024 && i < 1040)
			assert(image[i] == ((l->data_pa + (i-1024)*4096) | 0x60000000000e43ull));
		else if (i != 0 && i != 520) assert(!image[i]);
	}
	image[1040] = image[1024];
	assert(!venus_cp_table(l,false));
	image[1040] = 0;
	fail_release = true;
	assert(!venus_cp_close() && assigned);
	fail_release = false;
	assert(venus_cp_close() && !assigned && !locked);
	assert(venus_cp_alloc(l));
	l->data_pa = l->table_pa;
	assert(!venus_cp_table(l,true));
	l->data_pa = 0x97600000;
	assert(!venus_cp_table(l,true));
	l->uncertain = true;
	assert(!venus_cp_close());
	free(image);
	puts("Venus CP: 16 PTEs, descriptor isolation, detach and quarantine passed");
}
