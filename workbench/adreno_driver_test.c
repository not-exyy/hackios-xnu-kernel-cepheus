/*
 * The GPU's driver (drivers/board/adreno.c), compiled as it is, its pieces called one at a time
 * against a model of the registers they touch: the clock controllers' (a power switch that follows
 * its collapse bit, the frequency counter counting what is selected onto it), the SMMU's, the
 * GMU's message queues in memory of the test's, and the display interface's counters. The steps
 * as a whole, the GMU's firmware and the 3D core are not modelled; what is tested is the way back
 * (a panic's quiesce, the stop at the end of a run, the next kernel's stop of what an earlier one
 * left running) and the parts that read what the GPU block or a file hands them.
 *
 *   adreno_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <assert.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];
#include "../drivers/board/ipc.h"
LCK_MTX_DECLARE(hakios_aop_mailbox_lock, NULL);
static bool qmp_peer;

/* ---- the registers: every address a word, 0 until written; what writing some of them does ----------- */

#define REGS            8192
static struct {
	vm_offset_t address;
	uint32_t value;
	bool used;
} regs[REGS];

static uint32_t *
reg(vm_offset_t address)
{
	unsigned at = (unsigned)(address >> 2) % REGS;

	while (regs[at].used && regs[at].address != address) {
		at = (at + 1) % REGS;
	}
	if (!regs[at].used) {
		regs[at].used = true;
		regs[at].address = address;
		regs[at].value = 0;
	}
	return &regs[at].value;
}

/* every write, in order */
#define WRITES          8192
static struct {
	vm_offset_t address;
	uint32_t value;
} writes[WRITES];
static unsigned write_count;
static bool axi_vote_stuck, axi_clock_stuck;

/* the first write of `value` to `address` from write number `from` on; -1: none */
static int
written(vm_offset_t address, uint32_t value, unsigned from)
{
	for (unsigned i = from; i < write_count && i < WRITES; i++) {
		if (writes[i].address == address && writes[i].value == value) {
			return (int)i;
		}
	}
	return -1;
}

static unsigned
writes_to(vm_offset_t from, vm_offset_t to)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count && i < WRITES; i++) {
		n += writes[i].address >= from && writes[i].address < to;
	}
	return n;
}

/* where the model's blocks are: the test's phone's SoC file, as blocks_of_board() takes them */
#define GCC             0x00100000ul
#define GPUCC           0x03d90000ul
#define GMU             0x03d6a000ul
#define SMMU            0x03da0000ul
#define DISPCC          0x0af00000ul
#define INTF            0x0ae36000ul

static bool clock_runs[256];            /* which of the GPU clock controller's debug selections has a running clock */
static bool frames_run;                 /* the display interface's frame counter moves between any two reads */
static unsigned frame_reads;
static unsigned read_count;
static vm_offset_t first_reads[256];
static vm_offset_t history_changed;
static unsigned history_reads;
static bool cx_trial_testing, cx_trial_no_ack, cx_trial_no_release;
#define TEST_CX_GDSCR 0x02c9106cul
#define TEST_CX_HW    0x02c91540ul
static bool parent_testing, parent_change, parent_read_failure;
static unsigned parent_gate_reads;
static bool
parent_read_allowed(vm_offset_t a)
{
	return a == GCC || a == GCC + 0x0c || a == GCC + 0x38 || a == GCC + 0x52000 || a == GCC + 0x52004 ||
	    a == 0x02c91120 || a == 0x02c91124 || a == 0x02c91098 || a == 0x02c91064 || a == 0x02c9109c;
}
static bool rsc_locked;
static unsigned rsc_locks;

void hakios_rpmh_lock(void) { assert(!rsc_locked); rsc_locked = true; rsc_locks++; }
void hakios_rpmh_unlock(void) { assert(rsc_locked); rsc_locked = false; }

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (cx_trial_testing) {
		assert(address == GCC + 0x71004 || address == GCC + 0x7100c || address == GCC + 0x71018 ||
		    address == GCC + 0x71154 || address == TEST_CX_GDSCR || address == TEST_CX_HW ||
		    (parent_testing && parent_read_allowed(address)));
		if (parent_testing && address == GCC + 0x52004) {
			parent_gate_reads++;
			if (parent_read_failure)
				return ~0u;
			if (parent_change && parent_gate_reads == 5)
				*reg(address) ^= 1u << 16;
		}
	}
	if (address >= 0x18220000 && address < 0x18224000) {
		assert(rsc_locked);
		if (address == history_changed && ++history_reads == 2) *reg(address) ^= 1;
	}
	if (read_count < sizeof(first_reads) / sizeof(first_reads[0])) {
		first_reads[read_count] = address;
	}
	read_count++;
	if (address == INTF + 0xac) {           /* INTF_FRAME_COUNT */
		frame_reads++;
		if (frames_run && frame_reads < 100000) {
			(*reg(address))++;
		}
	}
	return *reg(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (write_count < WRITES) {
		writes[write_count].address = address;
		writes[write_count].value = value;
	}
	write_count++;
	if (cx_trial_testing) {
		assert(address == TEST_CX_GDSCR);
		if (value & 1) {
			if (!cx_trial_no_release) {
				value = 0x00222001;
				*reg(TEST_CX_HW) = 0x00005ff4;
			}
		} else if (!cx_trial_no_ack) {
			value = 0xf8222000;
			*reg(TEST_CX_HW) = 0x80001fe0;
		}
	}
	if (address == 0x17c0000c && qmp_peer) {
		const vm_offset_t base = 0x0c300000;
		*reg(base + QMP_OUR_LINK_ACK) = *reg(base + QMP_OUR_LINK);
		*reg(base + QMP_THEIR_CHANNEL) = *reg(base + QMP_OUR_CHANNEL);
		*reg(base + QMP_OUR_CHANNEL_ACK) = *reg(base + QMP_THEIR_CHANNEL_ACK);
	}
	if (address == GCC + 0x71154 && axi_vote_stuck) {
		value |= 1u;
	}
	if (address == GCC + 0x71154 && !axi_clock_stuck && (value & 1u)) {
		value = (value & ~(1u << 31)) | (1u << 4); /* controller status can change during a vote */
	}
	/* a power switch (CX, GX): on while its collapse bit is clear, at once */
	if (address == GPUCC + 0x106c || address == GPUCC + 0x100c) {
		value = value & 1 ? value & ~(1u << 31) : value | 1u << 31;
	}
	/* the frequency counter: started, it is done at once with a count of the ticks it ran for, 10 a tick of a clock that runs */
	if (address == GCC + 0x62038 && (value & 1u << 20)) {
		uint32_t select = *reg(GPUCC + 0x1568) & 0xff;

		*reg(GCC + 0x6203c) = 1u << 25 | (clock_runs[select] ? (value & 0xfffff) * 10 : 0);
	}
	*reg(address) = value;
}

/* ---- what the driver has of the kernel and the rest of the system --------------------------------------- */

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
#define VM_WIMG_IO 2
static unsigned io_maps, io_unmaps;
static bool fail_io_map;
static vm_offset_t mapped_phys;
static vm_offset_t mapped_base;
static void *arc_image;
static vm_size_t mapped_size;
static struct { vm_offset_t base; vm_size_t size; } mappings[4];
static unsigned map_depth;

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned flags)
{
	assert(!(phys & PAGE_MASK) && size && !(size & PAGE_MASK));
	io_maps++;
	mapped_phys = phys;
	mapped_size = size;
	if (flags == VM_WIMG_WCOMB) {
		assert(phys == 0x85f20000);
		mapped_base = (vm_offset_t)arc_image;
	} else {
		assert(flags == VM_WIMG_IO);
		mapped_base = phys;
	}
	if (fail_io_map || !mapped_base) {
		return 0;
	}
	assert(map_depth < sizeof(mappings) / sizeof(mappings[0]));
	mappings[map_depth].base = mapped_base;
	mappings[map_depth++].size = size;
	return mapped_base;
}

void
ml_io_unmap(vm_offset_t base, vm_size_t size)
{
	assert(map_depth && base == mappings[map_depth - 1].base && size == mappings[map_depth - 1].size);
	map_depth--;
	io_unmaps++;
}
uint64_t kvtophys(vm_offset_t va) { return va; }
void loader_return(void) {}
void MiniIOMobileFramebufferShow(const uint8_t *pixels __unused, uint32_t width __unused, uint32_t height __unused,
    uint32_t row_bytes __unused) {}
void HakiosGPUStart(void) {}
void HakiosGPUStop(void) {}
/* what the GPU's user clients hold, from BoardGPU.cpp (for the log at a fault): none here */
int hakios_gpu_memory_report(char *out, size_t room) { if (room > 0) { out[0] = 0; } return 0; }
void hakios_tl(const char *format __unused, ...) {}

/* the small image's files: none, unless a scenario puts one there */
static const uint8_t *image_data;
static uint64_t image_size;

const uint8_t *
hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size, int *disk_out)
{
	*disk_out = 1;
	*size = image_size;
	return image_data;
}

/* allocations of the kernel's memory, of which the one numbered fail_allocation (from 1) is refused */
static unsigned allocations, fail_allocation;

int
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	if (++allocations == fail_allocation) {
		return KERN_FAILURE;
	}
	return kmem_alloc_contig(map, address, size, PAGE_MASK, 0, 0, flags, tag);
}

/* TrustZone: no call is answered, and none is made on the host (an SMC there is not ours to make) */
#include "board/scm.h"
static unsigned scm_calls;
static int
test_scm_call(uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused, uint64_t second __unused,
    uint64_t third __unused, uint64_t *answer)
{
	scm_calls++;
	*answer = ~0ull;
	return -1;
}
#define hakios_scm_call test_scm_call

/*
 * Memory as the SMMU sees it: what this processor's cache held of a 4K page when it was last written
 * out (to_memory()). A page never written out holds, for the SMMU, whatever it held before.
 */
#include "board/cache.h"
#define SNAPSHOTS       64
static struct {
	vm_offset_t address;
	uint8_t bytes[4096];
} snapshots[SNAPSHOTS];
static unsigned snapshot_count;

static void
test_cache_flush(uintptr_t start, uintptr_t end)
{
	for (uintptr_t page = (start + 4095) & ~(uintptr_t)4095; page + 4096 <= end; page += 4096) {
		unsigned i;

		for (i = 0; i < snapshot_count && snapshots[i].address != page; i++) {
		}
		if (i == SNAPSHOTS) {
			continue;
		}
		snapshot_count += i == snapshot_count;
		snapshots[i].address = page;
		memcpy(snapshots[i].bytes, (const void *)page, 4096);
	}
}
#define hakios_cache_flush test_cache_flush

static bool
in_memory(const void *table)
{
	for (unsigned i = 0; i < snapshot_count; i++) {
		if (snapshots[i].address == (vm_offset_t)table) {
			return memcmp(snapshots[i].bytes, table, 4096) == 0;
		}
	}
	return false;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
/* Model the identity check independently of the SMEM reader. */
#define HAKIOS_ADRENO640_SOCINFO_H
static bool socinfo_matches = true;
static unsigned socinfo_reads;
static bool adreno640_socinfo(void) { socinfo_reads++; return socinfo_matches; }
static unsigned ddr_smem_reads;
static bool ddr_smem_v11;
static void adreno640_ddr_smem(bool v11) { ddr_smem_reads++; ddr_smem_v11 = v11; }
static unsigned rpm_version_reads;
static void adreno640_rpm_version(void) { rpm_version_reads++; }
#define HAKIOS_ADRENO640_FIRMWARE_H
static unsigned firmware_checks, pas_checks;
static bool adreno640_inspect_firmware(void) { firmware_checks++; return true; }
static bool adreno640_probe_pas_caps(void) { pas_checks++; return true; }
bool hakios_backlight_awake(void) { return true; }
void hakios_backlight_wait_on(void) { }
#define get adreno_get
#define set adreno_set
#include "board/board.c"
#include "board/adreno.c"
#undef get
#undef set
#include "cmd_db_image.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the test's phone with a GPU: its blocks where its SoC file has them, nothing said aloud waited for */
static void
phone(void)
{
	board = "phone-video";
	fake_delay_divisor = 100;
	gpu_profile = adreno_profile_for_board();
	CHECK(gpu_profile != NULL && blocks_of_board(), "the test's phone has a GPU and says where its blocks are");
	CHECK(gcc.phys == GCC && gpucc.phys == GPUCC && gmu.phys == GMU && smmu.phys == SMMU,
	    "the model is where the phone's SoC file puts the blocks");
	pause_ms = 0;
	*reg(GCC + GCC_GPU_CFG_AHB_CBCR) = CBCR_ENABLE;         /* (step 3: the clock controller's registers answer) */
	*reg(SMMU + SMMU_IDR0) = 16;                            /* 16 stream match registers */
	*reg(SMMU + SMMU_IDR1) = 3u << 28 | 7;                  /* 16 pages of 4K before the contexts, 7 contexts */
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* Supply a board-table row to exercise the public entry point independently of installed device packages. */
static struct hakios_board a640_board = {
	.name = "cepheus", .soc = "sm8150", .features = HAKIOS_HAS_GPU_A640, .clocks.gcc = GCC,
};

static void
a640_init(const char *arguments)
{
	found = &a640_board;
	looked = true;
	boot_args = arguments;
	hakios_adreno_init();
}

static void
a640_clocks(void)
{
	const vm_offset_t expected[] = { GCC + 0x71004, GCC + 0x7100c, GCC + 0x71018, GCC + 0x71154 };
	*reg(expected[3]) = 0x80000000;
	a640_init("adreno=1 gpu=0");
	CHECK(read_count == 4 && !memcmp(first_reads, expected, sizeof(expected)), "sample the four SM8150 GCC branches");
	CHECK(io_maps == 1 && io_unmaps == 1 && mapped_phys <= expected[0] &&
	    mapped_phys + mapped_size >= expected[3] + 4, "map the branch registers and release the mapping");
	CHECK(logged("GCC ddrss_gpu_axi CBCR 0x80000000"), "preserve the raw clock status");
	CHECK(write_count == 0 && gpu_profile == NULL, "clock inspection cannot publish a rendering profile");
}

static void
a640_valid_db(void)
{
	const uint16_t gfx[] = { 0, 64, 128, 192, 224, 256, 0, 0 }, cx[] = { 0, 48 }, mx[] = { 0, 64, 128 };
	const struct resource rails[] = {
		{ "gfx.lvl", 0x30010, gfx, sizeof(gfx) }, { "cx.lvl", 0x30020, cx, sizeof(cx) },
		{ "mx.lvl", 0x30030, mx, sizeof(mx) }
	};
	empty();
	slave(0, CMD_DB_ARC, rails, 3);
	arc_image = DB;
	*reg(0x0c3f000c) = 0x85f20000;
	*reg(0x0c3f0010) = SIZE;
}

static void
a640_rpmh(void)
{
	a640_valid_db();
	a640_init("adreno=2");
	CHECK(read_count == 6 && write_count == 0 && scm_calls == 0 && io_maps == 3 && io_unmaps == 3,
	    "four GCC and two descriptor reads, three released mappings, no hardware writes");
	CHECK(logged("ARC gfx.lvl at 0x30010: 6 levels, highest 256") && logged("OPPs: confirmed"), "valid reference levels");

	/* The ARC records are bounded by the firmware's size, even when the backing image is longer. */
	CHECK(!adreno640_arc_levels(DB, sizeof(*DB), NULL, NULL), "truncated resource records fail");
	struct cmd_db_entry *entry = (struct cmd_db_entry *)DB->data;
	entry[1].length = 1;
	CHECK(!adreno640_arc_levels(DB, SIZE, NULL, NULL), "odd or missing aux data fails");
	entry[1].length = 4;
	entry[0].length = 4;
	CHECK(!adreno640_arc_levels(DB, SIZE, NULL, NULL), "a GFX rail lacking NOM fails");
	entry[0].length = 16;
	DB->slave[0].header_offset = 1;
	CHECK(!adreno640_arc_levels(DB, SIZE, NULL, NULL), "unaligned entry tables fail");
	CHECK(canary_whole(), "no changes to the command database's canary");
}

static void
a640_hfi_plan(void)
{
	a640_valid_db();
	a640_init("adreno_hfi_plan=1 adreno=3");
	CHECK(read_count == 2 && first_reads[0] == 0x0c3f000c && first_reads[1] == 0x0c3f0010 &&
	    write_count == 0 && scm_calls == 0 && io_maps == 2 && io_unmaps == 2, "only the command DB descriptor and data");
	CHECK(logged("ARC gfx.lvl[5]=256") && logged("ARC mx.lvl[2]=128") && logged("ARC cx.lvl[1]=48"),
	    "all three live ARC vectors");
	CHECK(logged("GPU[5] kHz=585000 required=256 vote=0x01000205") &&
	    logged("GMU[1] kHz=200000 required=48 vote=0x00300101") &&
	    logged("6 GPU, 2 GMU, 59 words; unsent"), "board OPP frequencies and independently packed votes");
	CHECK(canary_whole() && gpu_profile == NULL, "preserve command database and software renderer");
}

static void
a640_trial_initial(void)
{
	cx_trial_testing = true;
	*reg(GCC + 0x71004) = 1;
	*reg(TEST_CX_GDSCR) = 0x00222001;
	*reg(TEST_CX_HW) = 0x00005ff4;
}

static void
a640_cx_trial_success(void)
{
	a640_trial_initial();
	a640_init("gpu=0 metal=0 adreno_cx_trial=1");
	CHECK(write_count == 2 && writes[0].value == 0x00222000 && writes[1].value == 0xf8222001,
	    "change only SW_COLLAPSE in the current value in each direction");
	CHECK(logged("on=1 restored=1 GDSCR=0x222001 HW_CTRL=0x5ff4") && io_maps == 2 &&
	    io_unmaps == io_maps && !scm_calls && !gpu_profile, "qualified ack, restored baseline and software rendering");
}

static void
a640_cx_trial_refused(void)
{
	a640_trial_initial();
	a640_init("adreno_cx_trial=1 metal=1");
	a640_init("adreno_cx_trial=2");
	a640_init("adreno_cx_trial=1 adreno=3");
	CHECK(read_count == 0 && io_maps == 0, "exclusive opt-in required");
	*reg(GCC + 0x71004) = 0x80000001;
	a640_init("adreno_cx_trial=1");
	CHECK(io_maps == 1 && read_count == 5, "halted cfg AHB prevents GPUCC mapping");
	*reg(GCC + 0x71004) = 1;
	*reg(TEST_CX_HW) = 0x80005ff4;
	a640_init("adreno_cx_trial=1");
	*reg(TEST_CX_HW) = 0x5ff4;
	*reg(TEST_CX_GDSCR) |= 2;
	a640_init("adreno_cx_trial=1");
	CHECK(!write_count && io_unmaps == io_maps && logged("initial state differs"), "no writes with foreign or inconsistent state");
}

static void
a640_test_parent_setup(void)
{
	a640_trial_initial();
	parent_testing = true;
	*reg(GCC) = 0xc0000001;
	*reg(GCC + 0x0c) = 0x107;
	*reg(GCC + 0x38) = 1;
	*reg(GCC + 0x52000) = 1;
	*reg(GCC + 0x52004) = 0x1605d7f;
	*reg(0x02c91120) = 1u << 31;
	*reg(0x02c91098) = 0x80004220;
	*reg(0x02c91064) = 1u << 31;
	*reg(0x02c9109c) = 1;
}

static void
a640_gmu_parent(void)
{
	a640_test_parent_setup();
	*reg(GCC + 0x52004) |= 1u << 16;
	a640_init("adreno_gmu_parent=1 gpu=0 metal=0");
	CHECK(rpm_version_reads == 1 && !firmware_checks && parent_gate_reads == 6,
	    "version after identity, three pairs of GCC samples");
	CHECK(writes_to(TEST_CX_GDSCR, TEST_CX_GDSCR + 4) == 2 && write_count == 2 && io_maps == io_unmaps,
	    "only the outer CX request/release, all mappings released");
	CHECK(logged("held_GPUCC_stable=1 held_GCC_same=1") && logged("CX_released=1 final_GCC_same=1") &&
	    logged("EVEN_DIV_CODE=0x1 AP_PLL0=1 GPU_DIV_GATE=1"), "inherited divided gate reported");
}

static void
a640_gmu_parent_changed(void)
{
	a640_test_parent_setup();
	parent_change = true;
	a640_init("adreno_gmu_parent=1");
	CHECK(logged("held_GPUCC_stable=1 held_GCC_same=1") && logged("CX_released=1 final_GCC_same=0") &&
	    write_count == 2 && (*reg(GCC + 0x52004) & (1u << 16)), "external change preserved after release");
}

static void
a640_gmu_parent_refused(void)
{
	a640_test_parent_setup();
	a640_init("adreno_gmu_parent=1 adreno_gmu_clocks=1");
	a640_init("adreno_gmu_parent=1 gpu=1");
	a640_init("adreno_gmu_parent=3");
	CHECK(!read_count && !socinfo_reads && !rpm_version_reads, "exclusive mode before identity or MMIO");
	socinfo_matches = false;
	a640_init("adreno_gmu_parent=1");
	CHECK(!read_count && !rpm_version_reads && !io_maps, "no access after failed SoC match");
	socinfo_matches = true;
	parent_read_failure = true;
	a640_init("adreno_gmu_parent=1");
	CHECK(!write_count && io_unmaps == io_maps && logged("before-CX: unavailable"), "absent baseline stops CX");
	parent_read_failure = false;
	*reg(0x02c91098) = 1;
	a640_init("adreno_gmu_parent=1");
	CHECK(write_count == 2 && io_unmaps == io_maps && logged("need stopped XO root") &&
	    !logged("held_GPUCC_stable=1"), "unexpected branch skips held snapshot and releases CX");
}

static void
a640_cx_trial_timeout(void)
{
	a640_trial_initial();
	cx_trial_no_ack = true;
	a640_init("adreno_cx_trial=1");
	CHECK(write_count == 2 && writes[1].value == 0x00222001 &&
	    logged("on=0 restored=1") && read_count < 1600, "unacknowledged request rolled back within poll bound");
	cx_trial_no_ack = false;
	cx_trial_no_release = true;
	a640_init("adreno_cx_trial=1");
	CHECK(write_count == 4 && logged("on=1 restored=0") && read_count < 4700 && io_maps == io_unmaps,
	    "stuck status reported after bounded release, with no further writes");
}

static void
a640_axi_vote(void)
{
	const vm_offset_t branch = GCC + 0x71154;
	a640_valid_db();
	*reg(branch) = CBCR_OFF;
	a640_init("adreno=3");
	CHECK(write_count == 2 && written(branch, CBCR_OFF | 1u, 0) == 0 && written(branch, 1u << 4, 0) == 1,
	    "one vote acquired and released, preserving changed status");
	CHECK(logged("clock acknowledged") && logged("AP vote released") && !map_depth, "confirmed and released");
	*reg(branch) = 1;
	a640_init("adreno=3");
	CHECK(write_count == 2 && *reg(branch) == 1 && logged("already held"), "an inherited AP vote is left alone");
	*reg(branch) = CBCR_OFF;
	axi_clock_stuck = true;
	a640_init("adreno=3");
	CHECK(write_count == 4 && *reg(branch) == CBCR_OFF && logged("clock timed out"), "timeout also releases the AP vote");
	axi_vote_stuck = true;
	a640_init("adreno=3");
	CHECK(write_count == 6 && logged("FAILED TO RELEASE") && !map_depth, "report a release that fails readback");
	*reg(0x0c3f000c) = 0;
	a640_init("adreno=3");
	CHECK(write_count == 6, "absent ARC resources prevent the clock test");
}

static void
a640_rpmh_bad_descriptor(void)
{
	*reg(0x0c3f000c) = 0xfffff000;
	*reg(0x0c3f0010) = 0x20000;
	a640_init("adreno=2");
	CHECK(io_maps == 2 && io_unmaps == 2 && read_count == 6 && write_count == 0 && logged("outside the SM8150 reservation"),
	    "a descriptor outside the reserved memory cannot map the reported address");
}

static void
a640_inventory(void)
{
	a640_init("gpu=0 metal=0");
	CHECK(!logged("A640 Gen2"), "normal software boots do not request an inventory");
	a640_init("adreno_profile=1 adreno=1");
	CHECK(logged("A640 Gen2") && logged("a630_sqe.fw") && logged("a640_gmu.bin") && logged("a640_zap.mdt"),
	    "the requested reference inventory identifies the three firmware names");
	a640_init("adreno_firmware=1 adreno=3");
	CHECK(firmware_checks == 1 && socinfo_reads == 0, "firmware inspection uses no SMEM or clocks");
	a640_init("adreno_pas_caps=1 adreno=3");
	CHECK(pas_checks == 1 && socinfo_reads == 0, "PAS discovery runs independently of the clock and ARC probes");
	a640_init("gpu=1 adreno=1");
	a640_init("adreno=21");
	CHECK(socinfo_reads == 0, "inventory and startup refusal need no live SoC query");
	a640_init("adreno_socinfo=1 adreno=2");
	CHECK(socinfo_reads == 1, "the explicit identity probe ends before GCC or RPMh");
	CHECK(logged("using software rendering"), "a requested startup reports the unavailable power path");
	socinfo_matches = false;
	a640_init("adreno_socinfo=2");
	CHECK(ddr_smem_reads == 0, "DDR SMEM descriptor stage requires the v2 identity");
	socinfo_matches = true;
	a640_init("adreno_socinfo=2");
	CHECK(ddr_smem_reads == 1 && !ddr_smem_v11, "validated v2 reaches only the global directory probe");
	a640_init("adreno_socinfo=3");
	CHECK(ddr_smem_reads == 2 && ddr_smem_v11, "explicit v1.1 comparison stage");
	CHECK(read_count == 0 && write_count == 0 && io_maps == 0 && gpu_profile == NULL, "no MMIO or rendering profile");
}

static void
a640_parent(void)
{
	const vm_offset_t aop = 0x0c300000;
	*reg(aop + QMP_MAGIC) = QMP_MAGIC_VALUE;
	*reg(aop + QMP_VERSION) = 1;
	*reg(aop + QMP_OUR_BOX_SIZE) = 128;
	*reg(aop + QMP_OUR_BOX) = 0x100;
	*reg(aop + 0x100) = 32;
	a640_init("adreno=4");
	CHECK(io_maps == 1 && mapped_phys == aop && io_unmaps == 1 && write_count == 0 && scm_calls == 0,
	    "after SoC verification only AOP message RAM was mapped and released");
	CHECK(logged("AOP AP mailbox pending length 32") && logged("GPUCC access deferred"),
	    "the mailbox status is reported without accessing CX");
	*reg(aop + QMP_OUR_BOX) = 0xfffffff0u;
	read_count = 0;
	a640_init("adreno=4");
	CHECK(read_count == 12 && write_count == 0, "descriptor outside the AOP mailbox cannot trigger a payload read");
}

static void
a640_qmp(void)
{
	const vm_offset_t base = 0x0c300000;
	*reg(base + QMP_MAGIC) = QMP_MAGIC_VALUE;
	*reg(base + QMP_VERSION) = 1;
	*reg(base + QMP_OUR_BOX) = 0x128;
	*reg(base + QMP_OUR_BOX_SIZE) = 728;
	*reg(base + QMP_THEIR_BOX) = 0x500;
	*reg(base + QMP_THEIR_BOX_SIZE) = 200;
	*reg(base + QMP_THEIR_LINK) = QMP_UP;
	const unsigned down[] = { QMP_THEIR_LINK_ACK, QMP_THEIR_CHANNEL, QMP_THEIR_CHANNEL_ACK,
		QMP_OUR_LINK, QMP_OUR_LINK_ACK, QMP_OUR_CHANNEL, QMP_OUR_CHANNEL_ACK };
	for (unsigned i = 0; i < sizeof(down) / sizeof(down[0]); i++) {
		*reg(base + down[i]) = QMP_DOWN;
	}
	*reg(base + 0x500) = 8;
	a640_init("adreno=5");
	CHECK(!write_count && logged("descriptor busy"), "leave an in-flight peer message alone");
	*reg(base + 0x500) = 0;
	a640_init("adreno=5");
	CHECK(logged("link ack timeout") && *reg(base + QMP_OUR_LINK) == QMP_DOWN,
	    "unresponsive peer has a bounded timeout and local close");
	qmp_peer = true;
	a640_init("adreno=5");
	CHECK(logged("QMP negotiation: acknowledged") && logged("link down 1"), "peer opened and closed");
	for (unsigned i = 0; i < sizeof(down) / sizeof(down[0]); i++) {
		CHECK(*reg(base + down[i]) == QMP_DOWN, "restored channel/link descriptor");
	}
	CHECK(writes_to(base + QMP_BOXES_FROM, base + 0xfff) == 0 && io_maps == io_unmaps,
	    "no payload writes or retained mappings");
}

static void
a640_rsc(void)
{
	const vm_offset_t rsc = 0x18220000;
	a640_valid_db();
	*reg(rsc + 0xc) = (16u << 27) | (12u << 12);
	vm_offset_t wake = rsc + 0xd00 + 7 * 672;
	*reg(wake + 0x1c) = 0x8021;
	*reg(wake + 0x34) = 0x30020; /* fake command DB's CX address */
	*reg(wake + 0x30) = 0x10108;
	*reg(wake + 0x38) = 5;
	*reg(wake + 0x34 + 5 * 20) = 0xdead0; /* other rail */
	*reg(wake + 0x34 + 15 * 20) = 0x30030; /* MX */
	a640_init("adreno_rsc_state=1");
	CHECK(rsc_locks == 1 && !rsc_locked && io_maps == 3 && io_unmaps == 3 && !write_count,
	    "one locked, read-only snapshot; all mappings released");
	CHECK(logged("DRV2 wake TCS7 CMD_ENABLE 0x8021, cx.lvl slots 0x1, mx.lvl slots 0x8000") &&
	    logged("slot 0 cx.lvl MSGID 0x10108 DATA 0x5") && logged("applied AP rail votes remain unknown"),
	    "only matching enabled commands are reported");
	unsigned at = 2; /* first two reads are the command database descriptor */
	CHECK(first_reads[at++] == rsc + 0xc, "DRV2 configuration precedes the slots");
	for (unsigned n = 0; n < 8; n++) {
		vm_offset_t tcs = rsc + 0xd00 + n * 672;
		CHECK(first_reads[at++] == tcs + 0x1c, "TCS%u enable mask", n);
		if (n == 7) {
			const uint32_t offsets[] = { 0x34, 0x30, 0x38, 0x34 + 100, 0x34 + 300, 0x30 + 300, 0x38 + 300 };
			for (unsigned j = 0; j < sizeof(offsets) / sizeof(offsets[0]); j++) {
				CHECK(first_reads[at++] == tcs + offsets[j], "only selected queue words (index %u)", j);
			}
		}
		CHECK(first_reads[at++] == tcs + 0x1c, "TCS%u mask sampled again", n);
	}
	CHECK(read_count == at, "no hidden or extra register reads");
	*reg(rsc + 0xc) = (16u << 27) | (7u << 12);
	read_count = 0;
	a640_init("adreno_rsc_state=1");
	CHECK(read_count == 3 && rsc_locks == 2 && logged("cannot describe the eight public TCS"),
	    "insufficient hardware window count stops before CMD_ENABLE");
	*reg(rsc + 0xc) = (17u << 27) | (8u << 12);
	read_count = 0;
	a640_init("adreno_rsc_state=1");
	CHECK(read_count == 3 && rsc_locks == 3 && !rsc_locked && !write_count, "unsupported NCPT also stops");
}

static void
a640_history_setup(void)
{
	a640_valid_db();
	vm_offset_t base = 0x18220000, t0 = base + 0xd00, t1 = t0 + 672;
	*reg(base + 0xc) = 0x800c8104;
	*reg(t0 + TCS_STATUS) = *reg(t1 + TCS_STATUS) = 1;
	*reg(t0 + TCS_CMD_ADDR(5)) = 0x50000;
	*reg(t0 + TCS_CMD_ADDR(15)) = 0x30020;
	*reg(t0 + TCS_CMD_MSGID(15)) = MSGID_WRITE_4_BYTES | MSGID_RESPONSE;
	*reg(t0 + TCS_CMD_DATA(15)) = 1;
	*reg(t1 + TCS_CMD_ENABLE) = 3;
	*reg(t1 + TCS_CMD_ADDR(0)) = *reg(t1 + TCS_CMD_ADDR(1)) = 0x30030;
	*reg(t1 + TCS_CMD_DATA(0)) = 0x20;
	*reg(t1 + TCS_CMD_MSGID(1)) = MSGID_WRITE_4_BYTES;
	*reg(t1 + TCS_CMD_DATA(1)) = 9; /* write with an index outside the published MX table */
}

static void
a640_history(void)
{
	a640_history_setup();
	a640_init("adreno_rsc_state=2");
	CHECK(rsc_locks == 1 && !rsc_locked && io_maps == 3 && io_unmaps == 3 && !write_count && !scm_calls,
	    "history is captured once under the RPMh lock");
	CHECK(logged("TCS0 slot=15 cx.lvl enabled=0 MSGID=0x10108 DATA=0x1 comparable=1") &&
	    logged("TCS1 slot=0 mx.lvl enabled=1 MSGID=0 DATA=0x20 comparable=0") &&
	    logged("TCS1 slot=1 mx.lvl enabled=1 MSGID=0x10008 DATA=0x9 comparable=0"), "disabled/enabled entries; framing and index");
	CHECK(logged("TCS0 CMD_ENABLE=0 nonzero=2 matches=1 comparable=1") &&
	    logged("TCS1 CMD_ENABLE=0x3 nonzero=2 matches=2 comparable=0"), "nonzero and comparable counts");
	unsigned slots[2][16] = {{0}};
	CHECK(read_count < 256, "entire trace fits");
	for (unsigned i = 2; i < read_count; i++) {
		vm_offset_t addr = first_reads[i];
		if (addr == 0x1822000c) continue;
		bool allowed = false;
		for (unsigned n = 0; n < 2; n++) {
			vm_offset_t t = 0x18220d00 + n * 672;
			allowed |= addr == t + TCS_STATUS || addr == t + TCS_CMD_ENABLE;
			for (unsigned j = 0; j < 16; j++) {
				if (addr == t + TCS_CMD_ADDR(j)) { slots[n][j]++; allowed = true; }
				if ((!n && j == 15) || (n && j < 2))
					allowed |= addr == t + TCS_CMD_MSGID(j) || addr == t + TCS_CMD_DATA(j);
			}
		}
		CHECK(allowed, "history never reads non-target data or outside ACTIVE sets");
	}
	for (unsigned n = 0; n < 2; n++)
		for (unsigned j = 0; j < 16; j++) CHECK(slots[n][j] == 2, "all 32 address words compared");
}

static void
a640_history_unstable(void)
{
	vm_offset_t t = 0x18220d00;
	const vm_offset_t changes[] = { 0x1822000c, t+TCS_STATUS, t+TCS_CMD_ENABLE, t+TCS_CMD_ADDR(5),
	    t+TCS_CMD_ADDR(15), t+TCS_CMD_MSGID(15), t+TCS_CMD_DATA(15) };
	for (unsigned n = 0; n < sizeof(changes)/sizeof(changes[0]); n++) {
		a640_history_setup();
		history_changed = changes[n];
		history_reads = 0;
		a640_init("adreno_rsc_state=2");
		CHECK(history_reads >= 2 && logged("RSC history unavailable") && !logged("ACTIVE=2 slots=16 idle=1 stable=1"),
		    "changed address %#lx makes the whole observation inconclusive", (unsigned long)changes[n]);
	}
	history_changed = 0;
	a640_history_setup();
	*reg(t + 672 + TCS_STATUS) = 0;
	read_count = 0;
	a640_init("adreno_rsc_state=2");
	CHECK(read_count == 5 && !write_count && !rsc_locked && io_maps == io_unmaps,
	    "busy second ACTIVE window prevents access to every slot of both windows");
}

static void
a640_refused(void)
{
	a640_board.name = "other";
	a640_init("adreno=1");
	a640_board.name = "cepheus";
	a640_board.soc = "other";
	a640_init("adreno=1");
	a640_board.soc = "sm8150";
	a640_board.features |= HAKIOS_HAS_GPU_A660;
	a640_init("adreno=1");
	a640_board.features = HAKIOS_HAS_GPU_A640;
	a640_board.clocks.gcc = 0x120000;
	a640_init("adreno=1");
	CHECK(io_maps == 0 && logged("unexpected SM8150 GCC"), "mismatched identity, features or GCC cannot map");
	a640_board.clocks.gcc = GCC;
	socinfo_matches = false;
	a640_init("adreno=2");
	CHECK(io_maps == 0 && io_unmaps == 0, "hardware identity mismatch ends both stages");
	socinfo_matches = true;
	fail_io_map = true;
	a640_init("adreno=1");
	CHECK(io_maps == 1 && io_unmaps == 0 && logged("could not map"), "an unsuccessful mapping ends the probe");
	a640_board.features = HAKIOS_HAS_GPU_A660;
	a640_board.gpu.chip_id = 0x06040001;
	a640_board.gpu.speed_count = 1;
	a640_init("gpu=1");
	CHECK(!gpu_profile && read_count == 0 && write_count == 0, "an A640 cannot enter the A660 path");
}

static void
faults_after_reset(void)
{
	uint64_t value;
	phone();
	CHECK(hakios_gpu_parameter(0x09, &value) && value == 0, "no reset reported before recovery");
	need(&gpu);
	need(&gmu);
	need(&gbif);
	gpu_kept = true;
	gpu_recover = 1;
	CHECK(!hakios_gpu_recover() && hakios_gpu_parameter(0x09, &value) && value == 0,
	    "a failed bus halt does not count as a reset");
	*reg(gpu.base + RBBM_GBIF_HALT_ACK) = 1;
	*reg(gbif.base + GBIF_HALT_ACK) = 3;
	CHECK(!hakios_gpu_recover(), "the model acknowledges the halt but cannot restart the 3D core");
	CHECK(written(gpu.base + RBBM_SW_RESET_CMD, 1, 0) >= 0 && hakios_gpu_parameter(0x09, &value) && value == 1,
	    "GET_PARAM reports the hardware reset even when restart fails");
}

/*
 * A panic's quiesce with the core's second stream sent through context 0 (adreno_stream1=1, the
 * default): that stream is sent to fault too, before context 0 stops translating
 */
static void
quiesce_second_stream(void)
{
	phone();
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	core_space_is_on = second_stream_is_on = true;
	*reg(SMMU + SMMU_SMR(CORE_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | CORE_STREAM;
	*reg(SMMU + SMMU_SMR(SECOND_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	*reg(SMMU + SMMU_S2CR(SECOND_MATCH)) = core_space.context;
	*reg(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR) = SMMU_SCTLR_ON | core_space.control;
	hakios_adreno_quiesce();

	int smr = written(SMMU + SMMU_SMR(SECOND_MATCH), 0, 0), s2cr = written(SMMU + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT, 0);
	int sctlr = written(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR, 0, 0);

	CHECK(*reg(SMMU + SMMU_SMR(SECOND_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(SECOND_MATCH)) == SMMU_S2CR_FAULT,
	    "the second stream matches nothing and faults: smr %#x, s2cr %#x", *reg(SMMU + SMMU_SMR(SECOND_MATCH)),
	    *reg(SMMU + SMMU_S2CR(SECOND_MATCH)));
	CHECK(sctlr >= 0 && smr >= 0 && s2cr >= 0 && smr < sctlr && s2cr < sctlr,
	    "before context 0's translation is off (writes %d, %d; sctlr %d)", smr, s2cr, sctlr);
	CHECK(*reg(SMMU + SMMU_SMR(CORE_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(CORE_MATCH)) == SMMU_S2CR_FAULT,
	    "and the core's own stream as before");
}

/* every table the SMMU can reach from the root is in memory as it is here, or is marked to go there with the next commit */
static unsigned
tables_not_in_memory(const struct gpu_space *space)
{
	unsigned missing = 0;

	for (uint32_t i = 0; i < space->table_count; i++) {
		const uint64_t *table = space->tables[i].table;
		bool reachable = table == space->root;

		for (uint32_t j = 0; j < space->table_count && !reachable; j++) {
			if (j != i && space->tables[j].table != NULL) {
				for (unsigned e = 0; e < 512; e++) {
					if ((space->tables[j].table[e] & 1) && (space->tables[j].table[e] & PTE_ADDRESS) == space->tables[i].phys) {
						reachable = true;
					}
				}
			}
		}
		if (reachable && !space->tables[i].changed && !in_memory(table)) {
			fprintf(stderr, "table %u (%p) is reached and neither in memory nor marked changed\n", i, (const void *)table);
			missing++;
		}
	}
	return missing;
}

/*
 * A mapping whose table at the last level cannot be made, after the one above it has been made and
 * linked into the root: that table, empty here, is not empty in memory until it is written out
 */
static void
map_fails_between_levels(void)
{
	static struct gpu_space space = { .name = "the test's", .context = 0 };

	phone();
	/* a page of the kernel's holds four tables: the root and two below it for the first page mapped, one more for the next */
	CHECK(space_map(&space, 0x01000000, 0x80000000, PTE_CORE), "the first page is mapped");
	CHECK(space.table_count == 3 && allocations == 1, "with three tables of one page (%u, %u)", space.table_count, allocations);
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0, "all three in memory");
	fail_allocation = 2;
	CHECK(!space_map(&space, 0x40000000, 0x80001000, PTE_CORE), "a page a gigabyte on is not, there being no memory");
	CHECK(space.table_count == 4, "a table below the root was made before (%u)", space.table_count);
	CHECK(tables_not_in_memory(&space) == 0, "what the SMMU can reach is in memory or goes there with the next commit");
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0 && in_memory(space.tables[3].table), "and after that commit, in memory");
}

/* hakios_gpu_unmap() of addresses nothing was mapped at: no tables are made for them */
static void
unmap_makes_no_tables(void)
{
	phone();
	CHECK(hakios_gpu_map(0x01000000, 0x80000000, false), "a page is mapped");
	CHECK(core_space.table_count == 3, "with three tables (%u)", core_space.table_count);
	hakios_gpu_unmap(0x40000000, 0x10000);
	CHECK(core_space.table_count == 3, "an unmap where nothing was mapped makes none (%u tables)", core_space.table_count);
	CHECK(core_space.root[1] == 0, "nor an entry in the root for them: %#llx", (unsigned long long)core_space.root[1]);
	hakios_gpu_unmap(0x01200000, 0x1000);
	CHECK(core_space.table_count == 3, "nor where the level above has a table and the level below none (%u)",
	    core_space.table_count);
	hakios_gpu_unmap(0x01000000, 0x1000);
	CHECK(core_space.table_count == 3 && core_space.tables[2].table[0] == 0, "the page mapped is unmapped (%#llx)",
	    (unsigned long long)core_space.tables[2].table[0]);
	allocations = 0;
	fail_allocation = 0;
	hakios_gpu_unmap(0x7f00000000ull, 0x4000);
	CHECK(allocations == 0, "and no memory was asked for (%u)", allocations);
}

/*
 * The next kernel's step 4 finds CX on with the GMU's clocks running: the register bus's clock reads
 * 0 in its control register, as on the phone, but measures running. The whole of the stop is done
 */
static void
stale_stop_measures_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_AHB_CBCR) = 0;
	clock_runs[GPUCC_DEBUG_AHB] = true;
	*reg(SMMU + SMMU_SMR(0)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16;
	*reg(SMMU + SMMU_SMR(1)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | GMU_STREAM;
	*reg(SMMU + SMMU_SMR(2)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(written(GMU + GMU_CM3_SYSRESET, 1, 0) >= 0, "the GMU's processor is put into reset: %s", log_text);
	for (uint32_t match = 0; match < 3; match++) {
		CHECK(written(SMMU + SMMU_SMR(match), 0, 0) >= 0 && written(SMMU + SMMU_S2CR(match), SMMU_S2CR_FAULT, 0) >= 0,
		    "stream table entry %u is taken away", match);
	}
	CHECK(!logged("the GMU's clocks are off"), "the clocks are not said to be off: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on again for the steps");
}

/* ... and one whose register bus has no clock by measurement either: CX alone is switched off, nothing of the GMU touched */
static void
stale_stop_without_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(logged("the GMU's clocks are off"), "said: %s", log_text);
	CHECK(writes_to(GMU, GPUCC) == 0 && writes_to(SMMU, SMMU + 0x20000) == 0, "the GMU and the SMMU are not written");
	CHECK(written(GPUCC + GPUCC_CX_GDSCR, GDSC_POWER_ON | GDSC_SW_COLLAPSE, 0) >= 0, "CX is switched off first");
}

/*
 * The steps from 4 on (adreno_skip=0xe: the earlier ones read what the model does not have), on a phone whose GPU bus
 * clock does not come on: step 5 fails, after CX and the memory interconnect's clock were switched on by the run
 */
static void
steps_from_4(const char *arguments)
{
	phone();
	boot_args = arguments;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_SW_COLLAPSE;
	*reg(GCC + GCC_GPU_SNOC_DVM_GFX_CBCR) = CBCR_OFF;      /* (stays off, and step 5 must have it) */
	hakios_adreno_init();
}

/* a step fails after CX was switched on (here 5; the same for 6 to 13): CX goes off again, and the clocks step 5 voted for */
static void
stop_after_cx(void)
{
	steps_from_4("adreno=5 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 5: FAILED") && written(GPUCC + GPUCC_CX_GDSCR, 0, 0) >= 0, "CX was switched on, and step 5 failed: %s",
	    log_text);
	CHECK(!(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON), "CX is off at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
	CHECK(!(*reg(GCC + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE), "and the bus clock step 5 turned on");
}

/* a run that stops where adreno=N asked, before step 13, nothing failed: CX stays on, for the next kernel's adreno_only=N+1 */
static void
stop_as_asked_keeps_cx(void)
{
	steps_from_4("adreno=4 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 4: done") && !logged("FAILED"), "step 4 done: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
}

/* ... and one that found CX on and could not switch it off: it is not switched off at the end either (it was not ours) */
static void
stop_with_cx_not_ours(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = 0;
	*reg(GPUCC + GPUCC_CX_HW_CTRL) = GDSC_POWER_ON;         /* (on by the other register, which a collapse does not change here) */
	CHECK(step_cx_power(), "step 4 goes on with CX as it is");
	write_count = 0;
	gpu_block_stop();
	CHECK(writes_to(GPUCC, GPUCC + 0x9000) == 0, "nothing of the GPU's clock controller is written at the end");
}

/* the GMU's message queues, in memory of the test's */
static void
queues(void)
{
	phone();
	step = newest_step = 17;
	hfi = calloc(1, HFI_QUEUE_AT(HFI_QUEUES));
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].words = HFI_QUEUE_WORDS;
	}
}

static void
answer(uint32_t *words, unsigned count)
{
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(1));

	for (unsigned i = 0; i < count; i++) {
		data[hfi->queue[1].write % HFI_QUEUE_WORDS] = words[i];
		hfi->queue[1].write = (hfi->queue[1].write + 1) % HFI_QUEUE_WORDS;
	}
	hfi->queue[1].write = (hfi->queue[1].write + 3) / 4 * 4 % HFI_QUEUE_WORDS;
}

/* an answer of two words has no verdict: it is not a yes; one of three with a 0 in its third is */
static void
short_answer(void)
{
	uint32_t verdict = 0, two[2] = { HFI_ANSWER << 16 | 2 << 8 | HFI_PERF_TABLE, 5u << 20 },
	         three[3] = { HFI_ANSWER << 16 | 3 << 8 | HFI_PERF_TABLE, 6u << 20, 0 };
	bool answered;

	queues();
	answer(two, 2);
	answered = hfi_receive(1, 5, &verdict);
	CHECK(!(answered && verdict == 0), "an answer of two words is not taken for a yes (answered %d, verdict %#x)", answered,
	    verdict);
	CHECK(hfi->queue[1].read == hfi->queue[1].write, "it is read past");
	verdict = ~0u;
	answer(three, 3);
	CHECK(hfi_receive(1, 6, &verdict) && verdict == 0, "one of three words with a 0 is (verdict %#x)", verdict);
}

/* the GMU's report of an error: its text goes into the log without what is not a printable character */
static void
error_text(void)
{
	volatile uint32_t *data;
	uint32_t ignored = 0, message[8] = { HFI_ERROR | 8 << 8, 7u << 16 | 3 };

	queues();
	memcpy(&message[2], "\x1b[2Jbad\n\xff\x7fok", 13);
	data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(2));
	for (unsigned i = 0; i < 8; i++) {
		data[i] = message[i];
	}
	hfi->queue[2].write = 8;
	hfi_receive(2, ~0u, &ignored);
	CHECK(logged("THE GMU REPORTS AN ERROR: 7, 3, \"?[2Jbad???ok\""), "said, filtered: %s", log_text);
	CHECK(strchr(log_text, 0x1b) == NULL && strchr(log_text, 0x7f) == NULL && strchr(log_text, (char)0xff) == NULL,
	    "no escape, DEL or byte above 0x7e in the log");
}

/* a zap shader's header file of three bytes: refused, and no byte past its end is read (the sanitizers say so) */
static void
zap_header_short(void)
{
	uint8_t *file = malloc(3);
	uint64_t phys = 0;

	phone();
	memcpy(file, "\177EL", 3);
	image_data = file;
	image_size = 3;
	CHECK(!zap_header(&phys), "refused");
	CHECK(logged("that is not such a header"), "and said: %s", log_text);
	free(file);
}

/* display_probe=1 on an interface whose frame counter never holds still between two reads: it gives up, and does not hang */
static void
display_probe_bounded(void)
{
	phone();
	CHECK(display_layout_known(), "the test's phone has a display");
	*reg(GCC + GCC_DISP_AHB_CBCR) = CBCR_ENABLE;
	*reg(DISPCC + DISPCC_MDSS_CORE_GDSCR) = GDSC_POWER_ON;
	*reg(DISPCC + DISPCC_MDSS_AHB_CBCR) = CBCR_ENABLE;
	frames_run = true;
	display_probe();
	CHECK(frame_reads < 1000, "the frame counter was read %u times", frame_reads);
	CHECK(logged("the interface's counters"), "and the probe got to its end: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a640_clocks", a640_clocks }, { "a640_inventory", a640_inventory }, { "a640_refused", a640_refused },
		{ "a640_rpmh", a640_rpmh }, { "a640_rpmh_bad_descriptor", a640_rpmh_bad_descriptor },
		{ "a640_axi_vote", a640_axi_vote },
		{ "a640_parent", a640_parent }, { "a640_qmp", a640_qmp },
		{ "a640_history", a640_history }, { "a640_history_unstable", a640_history_unstable }, { "a640_rsc", a640_rsc }, { "a640_hfi_plan", a640_hfi_plan },
		{ "a640_cx_trial_success", a640_cx_trial_success }, { "a640_cx_trial_refused", a640_cx_trial_refused },
		{ "a640_cx_trial_timeout", a640_cx_trial_timeout }, { "a640_gmu_parent", a640_gmu_parent },
		{ "a640_gmu_parent_changed", a640_gmu_parent_changed },
		{ "a640_gmu_parent_refused", a640_gmu_parent_refused },
		{ "faults_after_reset", faults_after_reset },
		{ "quiesce_second_stream", quiesce_second_stream }, { "map_fails_between_levels", map_fails_between_levels },
		{ "unmap_makes_no_tables", unmap_makes_no_tables }, { "stale_stop_measures_ahb", stale_stop_measures_ahb },
		{ "stale_stop_without_ahb", stale_stop_without_ahb }, { "stop_after_cx", stop_after_cx },
		{ "stop_as_asked_keeps_cx", stop_as_asked_keeps_cx },
		{ "stop_with_cx_not_ours", stop_with_cx_not_ours }, { "short_answer", short_answer }, { "error_text", error_text },
		{ "zap_header_short", zap_header_short }, { "display_probe_bounded", display_probe_bounded },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
