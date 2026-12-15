/* SPDX-License-Identifier: APSL-2.0 */

enum { V640_WORKER_OK = 1, V640_WORKER_REFUSED, V640_WORKER_TIMEOUT, V640_WORKER_MODE };

static struct {
	volatile uint32_t next, done;
	uint32_t count, test_smr0;
	struct { uint32_t address; volatile uint32_t value; } items[3 + 2 * V640_KGSL_MAX_SLOTS + 2 * V640_KGSL_MAX_BANKS];
} v640_worker __attribute__((aligned(64)));
_Static_assert(__builtin_offsetof(__typeof__(v640_worker), items) == 16, "SMMU worker ABI");

/* x0 is the address of the shared RAM, with one address and value per entry. */
extern char v640_worker_entry[], v640_worker_end[];
__asm__ (
	".text\n"
	".balign 64\n"
	".globl v640_worker_entry\n"
	"v640_worker_entry:\n"
	"  msr daifset, #0xf\n"
	"  mrs x4, CurrentEL\n"
	"  cmp x4, #4\n"
	"  b.ne 2f\n"
	"  mrs x4, SCTLR_EL1\n"
	"  tbnz x4, #0, 2f\n"
	"  tbnz x4, #2, 2f\n"
	"  mov x5, x0\n"
	"  ldr w6, [x5, #12]\n"
	"  cbnz w6, 4f\n"
	"  ldr w2, [x5, #8]\n"
	"  mov w1, #0\n"
	"1:\n"
	"  add x3, x5, #16\n"
	"  add x3, x3, x1, lsl #3\n"
	"  add w1, w1, #1\n"
	"  str w1, [x5]\n"
	"  ldr w4, [x3]\n"
	"  dsb sy\n"
	"  tbnz w4, #31, 7f\n"
	"  ldr w4, [x4]\n"
	"  str w4, [x3, #4]\n"
	"  b 8f\n"
	"7:\n"
	"  and w4, w4, #0x7fffffff\n"
	"  ldr w7, [x3, #4]\n"
	"  str w7, [x4]\n"
	"8:\n"
	"  cmp w1, w2\n"
	"  b.lo 1b\n"
	"  b 6f\n"
	/* Stock SMMU masks probe, limited to inactive SME0 on cepheus. */
	"4:\n"
	"  mov w6, #0x0800\n"
	"  movk w6, #0x02ca, lsl #16\n"
	"  mov w1, #1\n"
	"  str w1, [x5]\n"
	"  dsb sy\n"
	"  ldr w4, [x6]\n"
	"  str w4, [x5, #20]\n"
	"  cbnz w4, 6f\n"
	"  mov w7, #5\n"
	"  str w7, [x6]\n"
	"  dsb sy\n"
	"  ldr w4, [x6]\n"
	"  str w4, [x5, #28]\n"
	"  tbnz w4, #31, 5f\n"
	"  mov w7, #0x04000000\n"
	"  str w7, [x6]\n"
	"  dsb sy\n"
	"  ldr w4, [x6]\n"
	"  str w4, [x5, #36]\n"
	"5:\n"
	"  str wzr, [x6]\n"
	"  dsb sy\n"
	"  ldr w4, [x6]\n"
	"  str w4, [x5, #44]\n"
	"6:\n"
	"  mov w4, #1\n"
	"  str w4, [x5, #4]\n"
	"  dsb sy\n"
	"2:\n"
	"  mov w0, #2\n"
	"  movk w0, #0x8400, lsl #16\n"
	"  smc #0\n"
	"3: wfe\n"
	"  b 3b\n"
	".globl v640_worker_end\n"
	"v640_worker_end:\n"
);

static void
v640_worker_add(uint32_t address)
{
	v640_worker.items[v640_worker.count++].address = address;
}

/* Only board-owned register addresses from the explicit attach test use this. */
static void
v640_worker_store(uint32_t address, uint32_t value)
{
	unsigned i = v640_worker.count;
	v640_worker_add(address | 0x80000000u);
	v640_worker.items[i].value = value;
}

static unsigned
v640_worker_run(uint32_t *last_register)
{
	const uint64_t mpidr = 7ULL << PLAT->core_shift;
	const uint64_t start = (uint64_t)(uintptr_t)&v640_worker;
	const uint64_t end = start + sizeof(v640_worker);
	v640_worker.next = v640_worker.done = 0;
	*last_register = 0;
	if (PLAT != &platform_cepheus || PLAT->psci_hvc || !v640_worker.count ||
	    (READ_SYSREG(MPIDR_EL1) & 0xffffff) == mpidr ||
	    psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0) != 1)
		return V640_WORKER_REFUSED;
	flush_dcache(start, end);
	clean_dcache((uintptr_t)v640_worker_entry, (uintptr_t)v640_worker_end);
	if (psci_call(PSCI_CPU_ON, mpidr, (uintptr_t)v640_worker_entry, start))
		return V640_WORKER_REFUSED;

	const uint64_t deadline = READ_SYSREG(CNTVCT_EL0) + READ_SYSREG(CNTFRQ_EL0);
	do {
		flush_dcache(start, start + 64);
		if (v640_worker.done && psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0) == 1) {
			flush_dcache(start, end);
			return V640_WORKER_OK;
		}
		v640_rx_delay(1000);
	} while (READ_SYSREG(CNTVCT_EL0) < deadline);

	if (!v640_worker.next && psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0) == 1)
		return V640_WORKER_MODE;
	if (v640_worker.next && v640_worker.next <= v640_worker.count)
		*last_register = v640_worker.items[v640_worker.next - 1].address & 0x7fffffffu;
	return V640_WORKER_TIMEOUT;
}
