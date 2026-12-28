/* Default survey is read-only. Only the explicit RAM test stages in
 * venus-live.h may install a mapping, enable VideoCC or start PAS. */
#include "scm.h"
#include "mdt.h"
#include <vm/pmap.h>
/* XNU BSD does not import the private ARM pmap declarations. As in
 * bsd/dev/dtrace/dtrace.c, this is a range check, not an ownership test. */
extern boolean_t pmap_valid_page(ppnum_t);

#define CEPH_VENUS_PIL_BASE 0x97600000u
#define CEPH_VENUS_PIL_BYTES 0x500000u
#define CEPH_VENUS_LINK_BASE 0x0f500000u
#define CEPH_VENUS_PAS 9u

static bool
venus_stage_image(uint8_t *scratch, uint32_t *total)
{
	uint64_t bytes = 0;
	const uint8_t *mdt = darwin_wifi_file("venus.mdt", &bytes);
	uint32_t n = mdt_segment_count(mdt, bytes, 5, 7020), hashes = 0;
	if (n != 5 || bytes != 7020 || !mdt_header_whole(mdt, n, bytes, &hashes) || hashes != 6808)
		return false;
	const uint8_t *a = darwin_wifi_file("venus.b00", &bytes);
	if (!a || bytes != 212 || memcmp(a, mdt, 212)) return false;
	const uint8_t *b = darwin_wifi_file("venus.b01", &bytes);
	if (!b || bytes != hashes || memcmp(b, mdt + 212, hashes)) return false;
	uint32_t end = 0;
	*total = 0;
	for (uint32_t i = 2; i < n; i++) {
		struct elf_segment s;
		mdt_segment(mdt, i, &s);
		if (!mdt_loaded(&s) || !(s.flags & (1u << 27)) || !s.file_size ||
		    !mdt_within(&s, CEPH_VENUS_LINK_BASE, CEPH_VENUS_PIL_BYTES))
			return false;
		uint32_t off = s.paddr - CEPH_VENUS_LINK_BASE;
		if (off < end) return false;
		char name[] = "venus.b00";
		name[8] = (char)('0' + i);
		const uint8_t *bin = darwin_wifi_file(name, &bytes);
		if (!bin || bytes != s.file_size) return false;
		memcpy(scratch + off, bin, s.file_size);
		if (memcmp(scratch + off, bin, s.file_size)) return false;
		end = off + s.memory_size;
		*total += s.file_size;
	}
	return end == 0x4ff020 && *total == 1099864;
}

/* Verify that the client sends one SYS_INIT then waits. The addresses
 * in this private table are never programmed into the IOMMU or VPU. */
static bool
venus_session_offline(void *private_ram)
{
	struct venus_hfi h;
	struct venus_session_config cfg = { .queues_iova = VENUS_IOVA_FIRST, .session = 1,
	    .bitrate = 4000000, .core_mask = 1, .inputs = 8, .outputs = 8 };
	struct venus_session *s = (void *)((uint8_t *)private_ram + VENUS_HFI_SHARED_BYTES);
	uint32_t *rx = (void *)(s + 1), kick = 0;
	struct venus_hfi_reply reply;
	_Static_assert(VENUS_HFI_SHARED_BYTES + sizeof(*s) + VENUS_HFI_RX_BYTES <= CEPH_VENUS_PIL_BYTES,
	    "private session storage");
	memset(private_ram, 0, CEPH_VENUS_PIL_BYTES);
	return !venus_hfi_init(&h, private_ram, VENUS_HFI_SHARED_BYTES, cfg.queues_iova) &&
	    !venus_session_init(s, &h, &cfg) &&
	    !venus_session_step(s, rx, VENUS_HFI_RX_BYTES, &reply, &kick) && kick == 1 &&
	    venus_session_step(s, rx, VENUS_HFI_RX_BYTES, &reply, &kick) == VENUS_HFI_AGAIN &&
	    s->state == VENUS_SYS && s->expected == VENUS_HFI_SYS_INIT_DONE && !kick;
}

static uint64_t
venus_uc_phys_xnu(uintptr_t va)
{
	return kvtophys((vm_offset_t)va);
}

static void
venus_survey(void)
{
	uint32_t probe = 0, writable = 1;
	if (!PE_parse_boot_argn("venus_probe", &probe, sizeof(probe)) || probe != 1 ||
	    !PE_parse_boot_argn("ufs_write", &writable, sizeof(writable)) || writable != 0 ||
	    !cepheus_camera() || fake || level != 5) return;
	if (venus_quarantined() || !venus_live_idle()) {
		__atomic_store_n(&venus_quarantine, true, __ATOMIC_RELEASE);
		say("venus-live: previous lease still owned\n");
		return;
	}
	struct venus_active active = {0};
	bool observed = !venus_power_survey(cmd_db, cmd_db_bytes) && venus_active_read(&active);
	say("venus-bus: verified=%u\n", (unsigned)observed);
	uint32_t pages = 0;
	for (uint64_t pa = CEPH_VENUS_PIL_BASE; pa < CEPH_VENUS_PIL_BASE + CEPH_VENUS_PIL_BYTES; pa += PAGE_SIZE)
		pages += !!pmap_valid_page((ppnum_t)(pa >> PAGE_SHIFT));
	say("venus: probe=1 pil=%#x bytes=%u xnu_range_pages=%u enabled=0\n",
	    CEPH_VENUS_PIL_BASE, CEPH_VENUS_PIL_BYTES, pages);

	uint64_t how = SCM_FAST | SCM_SIP | SCM_64, available = 0, answer = 0;
	int status = darwin_scm_call(how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_PAS_IS_SUPPORTED,
	    0, 0, &available);
	int response = -1;
	if (!status && available == 1)
		response = darwin_scm_call((how & ~SCM_FAST) | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE,
		    CEPH_VENUS_PAS, 0, 0, &answer);
	say("venus: PAS=9 query_rc=%d available=%llu support_rc=%d supported=%llu\n", status,
	    (unsigned long long)available, response, (unsigned long long)answer);

	if (smmu && SMMU_PHYS == 0x15000000)
		say("venus: sid=0x2300 mask=0x60 matches=%u unused=%u slots=%u\n", venus_matches, venus_unused, venus_slots);
	vm_offset_t scratch = 0;
	if (kmem_alloc(kernel_map, &scratch, CEPH_VENUS_PIL_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("venus: no staging RAM\n");
		return;
	}
	uint32_t total = 0;
	bool staged = venus_stage_image((void *)scratch, &total);
	say("venus: MDT staging=%u loaded_bytes=%u private_ram=1\n", (unsigned)staged, total);
	memset((void *)scratch, 0, CEPH_VENUS_PIL_BYTES);
	int rc = venus_hfi_selftest((volatile void *)scratch, VENUS_HFI_SHARED_BYTES);
	say("venus: HFI offline_selftest=%d dma=0 pas_start=0 hw_encoded=0\n", rc);
	bool gated = venus_session_offline((void *)scratch);
	say("venus-session: private_queue=1 waits_for_peer=%u hardware=0\n", (unsigned)gated);
	vm_offset_t tables = 0;
	unsigned mapped = 0;
	if (gated && kmem_alloc(kernel_map, &tables, VENUS_UC_TABLE_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
		mapped = venus_uc_build((uint64_t *)tables, (uint8_t *)scratch, venus_uc_phys_xnu);
		memset((void *)tables, 0, VENUS_UC_TABLE_BYTES);
		uint32_t stage = 0;
		if (observed && !rc && staged && !pages && mapped == 768 &&
		    PE_parse_boot_argn("venus_stage", &stage, sizeof(stage)) && stage && !session_stopping() &&
		    !venus_live(&active, stage, tables, scratch)) {
			__atomic_store_n(&venus_quarantine, true, __ATOMIC_RELEASE);
			say("venus-live: cleanup incomplete, retaining private memory\n");
			return;
		}
		kmem_free(kernel_map, tables, VENUS_UC_TABLE_BYTES);
	}
	say("venus-uc: queue_pages=%u private_table=1 installed=0\n", mapped);
	kmem_free(kernel_map, scratch, CEPH_VENUS_PIL_BYTES);
}
