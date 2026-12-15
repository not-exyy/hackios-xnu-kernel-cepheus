/* SPDX-License-Identifier: APSL-2.0
 * SM8150 external GCC TRION GPLL0 and GPU divider gate. CPU reads only.
 * Included by the bounded CX probe after adreno640_gmu_clock.h.
 */
#ifndef HAKIOS_ADRENO640_GMU_PARENT_H
#define HAKIOS_ADRENO640_GMU_PARENT_H

#define A640_GCC_PLL_PHYS  0x00100000ul
#define A640_GCC_VOTE_PHYS 0x00152000ul

struct a640_parent_state {
	uint32_t mode, user_ctl, opmode, pll_vote, branch_vote;
};

struct a640_parent_watch {
	vm_offset_t pll_map, vote_map;
	struct a640_parent_state before;
	bool baseline;
};

/* Use two disjoint device pages. The HLOS votes at GCC+0x52000/4 share a
 * physical page, which need not start at +0x52000 for every XNU page size. */
static bool
a640_parent_read(struct a640_parent_watch *p, const char *phase, struct a640_parent_state *out)
{
	vm_offset_t pll = p->pll_map + (A640_GCC_PLL_PHYS & PAGE_MASK);
	vm_offset_t vote = p->vote_map + (A640_GCC_VOTE_PHYS & PAGE_MASK);
	struct a640_parent_state first;
	for (unsigned pass = 0; pass < 2; pass++) {
		struct a640_parent_state s;
		s.mode = rd(pll);
		s.user_ctl = rd(pll + 0x0c);
		s.opmode = rd(pll + 0x38);
		s.pll_vote = rd(vote);
		s.branch_vote = rd(vote + 4);
		if (s.mode == ~0u || s.user_ctl == ~0u || s.opmode == ~0u ||
		    s.pll_vote == ~0u || s.branch_vote == ~0u || (pass && memcmp(&first, &s, sizeof(s)))) {
			printf("adreno: A640 GMU parent %s: unavailable or changing GCC snapshot\n", phase);
			return false;
		}
		first = s;
	}
	*out = first;
	printf("adreno: A640 GMU parent %s: MODE=%#x USER_CTL=%#x OPMODE=%#x PLL_VOTE=%#x BRANCH_VOTE=%#x\n",
	    phase, first.mode, first.user_ctl, first.opmode, first.pll_vote, first.branch_vote);
	printf("adreno: A640 GMU parent %s: LOCK=%u RUN_OUT=%u EVEN_DIV_CODE=%#x AP_PLL0=%u GPU_DIV_GATE=%u\n",
	    phase, first.mode >> 31, (unsigned)((first.mode & first.opmode & 1u) != 0),
	    (first.user_ctl >> 8) & 15u, first.pll_vote & 1u, (first.branch_vote >> 16) & 1u);
	return true;
}

static bool
a640_parent_begin(struct a640_parent_watch *p)
{
	p->pll_map = ml_io_map_unmappable(A640_GCC_PLL_PHYS & ~(vm_offset_t)PAGE_MASK, round_page(1), VM_WIMG_IO);
	if (p->pll_map)
		p->vote_map = ml_io_map_unmappable(A640_GCC_VOTE_PHYS & ~(vm_offset_t)PAGE_MASK, round_page(1), VM_WIMG_IO);
	if (!p->pll_map || !p->vote_map) {
		printf("adreno: A640 GMU parent: GCC mapping failed\n");
		return false;
	}
	p->baseline = a640_parent_read(p, "before-CX", &p->before);
	return p->baseline;
}

static void
a640_parent_held(struct a640_parent_watch *p, vm_offset_t cfg, vm_offset_t gdscr)
{
	struct a640_clock_access a = { cfg, gdscr };
	struct a640_clock_state first, last;
	struct a640_parent_state during;
	if (a640_gmu_clock_sample(&a, a640_clock_held, a640_clock_read_word, &first) != A640_CLOCK_STABLE) {
		printf("adreno: A640 GMU parent: GPUCC unavailable or changing\n");
		return;
	}
	printf("adreno: A640 GMU parent GPUCC: CMD=%#x CFG=%#x CX_GMU=%#x GX_GMU=%#x CXO=%#x\n",
	    first.word[A640_GMU_ROOT_CMD], first.word[A640_GMU_ROOT_CFG], first.word[A640_GMU_CX_BRANCH],
	    first.word[A640_GMU_GX_BRANCH], first.word[A640_GMU_XO_BRANCH]);
	if (first.word[A640_GMU_ROOT_CMD] != A640_ROOT_OFF || first.word[A640_GMU_ROOT_CFG] ||
	    a640_gmu_branch_state(first.word[A640_GMU_CX_BRANCH]) != A640_BRANCH_HALTED ||
	    a640_gmu_branch_state(first.word[A640_GMU_GX_BRANCH]) != A640_BRANCH_HALTED) {
		printf("adreno: A640 GMU parent: need stopped XO root and two halted branches\n");
		return;
	}
	if (!a640_parent_read(p, "held-CX", &during))
		return;
	bool stable = a640_gmu_clock_sample(&a, a640_clock_held, a640_clock_read_word, &last) == A640_CLOCK_STABLE &&
	    !memcmp(&first, &last, sizeof(first));
	printf("adreno: A640 GMU parent: held_GPUCC_stable=%u held_GCC_same=%u\n",
	    (unsigned)stable, (unsigned)!memcmp(&during, &p->before, sizeof(during)));
}

static void
a640_parent_end(struct a640_parent_watch *p, bool released)
{
	struct a640_parent_state last;
	if (p->baseline && a640_parent_read(p, released ? "after-release" : "exit", &last))
		printf("adreno: A640 GMU parent: CX_released=%u final_GCC_same=%u\n",
		    (unsigned)released, (unsigned)!memcmp(&last, &p->before, sizeof(last)));
	if (p->vote_map)
		ml_io_unmap(p->vote_map, round_page(1));
	if (p->pll_map)
		ml_io_unmap(p->pll_map, round_page(1));
}

#endif
