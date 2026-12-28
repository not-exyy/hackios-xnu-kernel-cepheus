/* SPDX-License-Identifier: APSL-2.0
 * Import the proven native A640 context into the existing HakiosGPU UAPI.
 * Mode 6 is a bounded RAM-boot diagnostic. RX2 cold-resets its lease after
 * 120 seconds, retaining every native backing allocation through reset.
 */
static bool
adreno640_native_adopt(void)
{
    struct v640_cp_memory *m = (void *)v640_cp_dma.va;
    const uint32_t rptr = v640_rx_read(V640_CP_RPTR), wptr = v640_rx_read(V640_CP_WPTR);
    if (!m || rptr != wptr || rptr >= RING_WORDS || !v640_blit_verified ||
        (v640_rx_read(V640_GX_STATUS) & 0xc0) ||
        !(v640_rx_read(V640_GX_GDSCR) & 0x80000000u))
        return false;
    static const struct adreno_board_profile profile = {
        .board = "cepheus", .model = "Adreno 640 Gen2", .firmware_directory = "fw/a640",
        .chip_id = 0x06040001, .gmem_bytes = 1024 * 1024,
        .primitive_fifo = 0x180000, .hang_cycles = 0x1fffff, .highest_bank_bit = 15,
        .gcc_debug_gpucc = 0x16b, .zap_must_authenticate = true,
        .speed_count = 2, .default_speed = 1, .speeds = {{0, 0}, {257000, 64}},
    };
    gpu_profile = &profile;
    if (v640_native_gx345) {
        static struct adreno_board_profile bounded;
        bounded = profile;
        bounded.speeds[2] = (struct adreno_speed){ 345000, 128 };
        bounded.speed_count = 3;
        bounded.default_speed = 2;
        gpu_profile = &bounded;
    }
    core_khz = gpu_profile->speeds[gpu_profile->default_speed].khz;
    gpu.base = v640_register(0x02c00000);
    gpu.phys = 0x02c00000;
    gmu.base = v640_register(0x02c6a000);
    gmu.phys = 0x02c6a000;
    gpucc.base = v640_register(0x02c90000);
    gpucc.phys = 0x02c90000;
    smmu.base = v640_register(0x02ca0000);
    smmu.phys = 0x02ca0000;
    smmu_page = 4096;
    smmu_pages = 8;
    smmu_contexts = 5;
    smmu_matches = 6;
    uint64_t *tables[] = {m->root, m->directory, m->ring_sqe_l3, m->scratch_l3,
                         ((struct v640_blit_pages *)v640_blit_dma.va)->l3};
    memset(&core_space, 0, sizeof(core_space));
    core_space.name = "native A640 graphics";
    core_space.context = 0;
    core_space.root = m->root;
    core_space.table_count = sizeof(tables) / sizeof(tables[0]);
    for (unsigned i = 0; i < core_space.table_count; ++i) {
        core_space.tables[i].table = tables[i];
        core_space.tables[i].phys = kvtophys((vm_offset_t)tables[i]);
    }
    core_ring = (struct gpu_block){CORE_RING_ADDRESS, sizeof(m->ring), (vm_offset_t)m->ring};
    core_sqe = (struct gpu_block){CORE_SQE_ADDRESS, sizeof(m->sqe), (vm_offset_t)m->sqe};
    core_scratch = (struct gpu_block){CORE_SCRATCH_ADDRESS, sizeof(m->scratch), (vm_offset_t)m->scratch};
    memset(m->scratch, 0, sizeof(m->scratch));
    hakios_cache_flush((uintptr_t)m->scratch, (uintptr_t)m->scratch + sizeof(m->scratch));
    ring_at = ring_sent = wptr;
    gpu_free[0].start = GPU_ADDRESSES_START;
    gpu_free[0].size = GPU_ADDRESSES_SIZE;
    gpu_free_count = 1;
    core_is_on = core_runs = core_space_is_on = zap_is_loaded = true;
    gpu_recover = 0;
    gpu_log = 1;
    gpu_fence = gpu_timed = 0;
    gpu_va = 2;
    quiet = true;
    a640_native_runtime_active = true;
    hakios_barrier();
    gpu_kept = true;
    HakiosGPUStart();
    extern bool HakiosGPUStarted(void);
    if (!HakiosGPUStarted()) {
        gpu_kept = false;
        return false;
    }
    printf("adreno-native: HakiosGPU ready chip=0x06040001 ASID=1 RPTR=%u WPTR=%u; bounded RAM diagnostic\n", rptr, wptr);
    return true;
}

static void __attribute__((noreturn))
adreno640_native_runtime_stop(void)
{
    extern void hakios_sound_quiesce(void);

#if CONFIG_QCOM_THERMAL
    extern void hakios_thermal_osm_restore(void);
    hakios_thermal_osm_restore();
#endif
    gpu_kept = false;
    hakios_barrier();
    hakios_sound_quiesce();
    printf("adreno-native: cold reset with native DMA backing retained\n");
    register uint64_t function __asm__("x0") = 0x84000009;
    __asm__ volatile("dsb sy\nsmc #0" : "+r"(function) ::
        "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
        "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    for (;;)
        __asm__ volatile("wfe");
}
