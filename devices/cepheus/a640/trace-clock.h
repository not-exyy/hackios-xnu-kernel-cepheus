/* Qualcomm EFIClock.h at 20bb8ae36c93fc16bbadda0e0a83f930c0c8a271,
 * boot_images/QcomPkg/Include/Protocol/EFIClock.h, lines 40, 56, 169, 799.
 * Include after the loader's efi.h, print(), trace_point() and trace_digits().
 * Invoke trace_clock_check() once as its own mode before initializing USB.
 */
#ifndef CEPHEUS_A640_TRACE_CLOCK_H
#define CEPHEUS_A640_TRACE_CLOCK_H

struct trace_clock_interface;
typedef efi_status (EFIAPI *trace_clock_lookup)(
    struct trace_clock_interface *, const char *, uintptr_t *);

/* Prefix from EFI_CLOCK_PROTOCOL 0x10006. Only ID lookups are callable. */
struct trace_clock_interface {
	uint64_t version;
	trace_clock_lookup get_clock_id;
	void (EFIAPI *unused[8])(void);
	trace_clock_lookup get_power_domain_id;
};
_Static_assert(sizeof(uintptr_t) == 8 &&
    offsetof(struct trace_clock_interface, get_clock_id) == 8 &&
    offsetof(struct trace_clock_interface, get_power_domain_id) == 80,
    "AArch64 EFI_CLOCK_PROTOCOL lookup ABI");

static unsigned
trace_clock_find(struct trace_clock_interface *clock, trace_clock_lookup lookup,
    const char *name, unsigned marker)
{
	uintptr_t id = 0;
	trace_point(marker);
	efi_status status = lookup(clock, name, &id);
	trace_point(marker + 1);
	if (status == 0) {
		print("trace: Clock lookup %s efi=0 id=%x\n", name, (uint64_t)id);
		return 1;
	}
	print("trace: Clock lookup %s efi=%x\n", name, status);
	return 0;
}

static void
trace_clock_check(void)
{
	static const efi_guid guid = { 0x241afae6, 0x885f, 0x4f6c,
	    { 0xa7, 0xea, 0xc2, 0x8e, 0xab, 0x79, 0xc3, 0xe5 } };
	void *interface = NULL;
	trace_point(40);
	efi_status status = BS->locate_protocol(&guid, NULL, &interface);
	trace_point(41);
	print("trace: Clock LocateProtocol efi=%x interface_present=%d\n",
	    status, (uint64_t)(interface != NULL));
	if (status != 0 || !interface) {
		trace_digits(58);
		return;
	}
	struct trace_clock_interface *clock = interface;
	print("trace: Clock version=%x\n", clock->version);
	if (clock->version != 0x10006 || !clock->get_clock_id || !clock->get_power_domain_id) {
		trace_digits(59);
		return;
	}
	/* NUL-terminated names in cepheus ClockDxe.efi, SHA-256
	 * 908b97e38e0594471f8e20df1176e6f10fbbbc44326f0db5691120680cd498bf.
	 * EFI_SUCCESS certifies a published ID. The ID can be zero. */
	unsigned cx = trace_clock_find(clock, clock->get_power_domain_id, "cx_gdsc", 42);
	unsigned smmu = trace_clock_find(clock, clock->get_power_domain_id,
	    "gcc_hlos1_vote_gpu_smmu_gds", 44);
	unsigned gmu = trace_clock_find(clock, clock->get_clock_id, "gpu_cc_cx_gmu_clk", 46);
	trace_digits(50 + cx + 2 * smmu + 4 * gmu);
}
#endif
