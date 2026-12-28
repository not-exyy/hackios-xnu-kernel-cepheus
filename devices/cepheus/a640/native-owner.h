/* SPDX-License-Identifier: APSL-2.0
 * Native XNU client of the resident RX2 power-floor owner.
 */
#include "gpu-lease.h"
extern int hakios_ufs_read_partition(const char *, uint64_t, uint8_t *, uint64_t, uint64_t *);
extern void hakios_loader_request_stop(void);

static volatile struct a640_gpu_lease *a640_native_lease;
static uint64_t a640_native_generation;
static uint32_t a640_native_sequence;
static bool a640_native_renewing;

#if CONFIG_QCOM_THERMAL
extern bool hakios_thermal_gx_preflight(void (*stop)(void));
#endif

/* Isolated short test only. RX2 has its own hard expiry after acquisition. */
static bool
a640_gx_bounded(uint32_t mode, uint32_t touch, uint32_t renew, uint32_t features)
{
    uint32_t seconds = 0, deadline = 0, writable = 1, ufs = 0, native = 1, temp = 1;
    PE_parse_boot_argn("thermal", &temp, sizeof(temp));
    return mode == 7 && !touch && !renew && !features && temp == 1 &&
        PE_parse_boot_argn("gpu_lease_secs", &deadline, sizeof(deadline)) && deadline >= 120 && deadline <= 300 &&
        PE_parse_boot_argn("loader_return_after", &seconds, sizeof(seconds)) && seconds && seconds <= deadline - 15 &&
        PE_parse_boot_argn("ufs", &ufs, sizeof(ufs)) && ufs == 2 &&
        PE_parse_boot_argn("ufs_native", &native, sizeof(native)) && !native &&
        PE_parse_boot_argn("ufs_write", &writable, sizeof(writable)) && !writable;
}

static bool
a640_native_request(unsigned operation)
{
    volatile struct a640_gpu_lease *p = a640_native_lease;
    if (!p || p->generation != a640_native_generation || a640_native_sequence == UINT32_MAX)
        return false;
    const uint32_t sequence = ++a640_native_sequence;
    p->operation = operation;
    p->request_generation = a640_native_generation;
    hakios_barrier();
    p->request = sequence;
    hakios_barrier();
    for (unsigned poll = 0; poll < 20000; ++poll) {
        if (p->reply == sequence) {
            hakios_barrier();
            printf("adreno-native: lease op=%u result=%u held=%u cx=%u mx=%u blocked=%u generation=%llx\n",
                operation, p->result, p->held, p->cx, p->mx, p->blocked, p->reply_generation);
            return p->reply_generation == a640_native_generation && !p->result && !p->blocked &&
                p->held == (operation != A640_LEASE_RELEASE) && p->cx >= 2 && p->cx <= 7 &&
                p->mx >= 2 && p->mx <= 7 && p->outcome_cx == 5 && p->outcome_mx == 5;
        }
        sleep_us(100);
    }
    printf("adreno-native: lease op=%u timed out\n", operation);
    return false;
}

static bool
a640_native_ufs(uint8_t digest[32])
{
    static uint8_t superblock[4096];
    uint64_t partition_size = 0;
    if (hakios_ufs_read_partition("darwin", 0, superblock, sizeof(superblock), &partition_size) ||
        partition_size < sizeof(superblock) || memcmp(superblock + 32, "NXSB", 4))
        return false;
    SHA256_CTX context;
    SHA256_Init(&context);
    SHA256_Update(&context, superblock, sizeof(superblock));
    SHA256_Final(digest, &context);
    return true;
}

static void
a640_native_renew_worker(__unused void *arg, __unused wait_result_t result)
{
    for (;;) {
        sleep_ms(30000);
        if (hakios_loader_stop_requested())
            return; /* Keep the established lease during the final archive save. */
        hakios_rpmh_lock();
        bool renewed = !__atomic_load_n(&a640_native_runtime_faulted, __ATOMIC_ACQUIRE) &&
            a640_native_request(A640_LEASE_RENEW);
        hakios_rpmh_unlock();
        if (!renewed) {
            printf("adreno-native: renewable lease failed, requesting orderly stop\n");
            hakios_loader_request_stop();
            return;
        }
    }
}

/* The RPMh lock is held by the startup caller. Only the worker sends requests after this. */
static bool
a640_native_start_renewal(void)
{
    thread_t worker;
    if (!a640_native_request(A640_LEASE_RENEW) ||
        kernel_thread_start(a640_native_renew_worker, NULL, &worker) != KERN_SUCCESS)
        return false;
    thread_set_thread_name(worker, "a640-lease");
    thread_deallocate(worker);
    return true;
}

static void
adreno640_native_run(uint32_t mode)
{
    uint64_t pa = 0;
    uint32_t touch = 0, gpu = 0, metal = 0, renew = 0, return_after = 0;
    uint8_t before[32], after[32];
    PE_parse_boot_argn("touchscreen", &touch, sizeof(touch));
    PE_parse_boot_argn("gpu", &gpu, sizeof(gpu));
    PE_parse_boot_argn("metal", &metal, sizeof(metal));
    PE_parse_boot_argn("gpu_lease_renew", &renew, sizeof(renew));
    if (mode == 7 && renew == 1 &&
        PE_parse_boot_argn("loader_return_after", &return_after, sizeof(return_after)) && return_after == 0)
        a640_native_renewing = true;
    if (mode > 7 || touch > 1 || (touch && mode != 7) || gpu || (metal != (mode == 7 ? 1u : 0u)) ||
        !PE_parse_boot_argn("gpu_lease_pa", &pa, sizeof(pa)) || !pa || (pa & 127) ||
        pa >= (1ULL << 36) - sizeof(struct a640_gpu_lease)) {
        printf("adreno-native: isolated power owner handoff unavailable\n");
        return;
    }
    const uint64_t base = pa & ~(uint64_t)PAGE_MASK;
    const vm_size_t bytes = round_page((pa - base) + sizeof(struct a640_gpu_lease));
    vm_offset_t mapped = ml_io_map_unmappable(base, bytes, VM_WIMG_WCOMB);
    if (!mapped)
        return;
    a640_native_lease = (void *)(mapped + pa - base);
    volatile struct a640_gpu_lease *p = a640_native_lease;
    if (p->magic != A640_GPU_LEASE_MAGIC || p->version != A640_GPU_LEASE_VERSION ||
        p->bytes != sizeof(*p) || p->reserved != 1 || !p->generation ||
        (a640_native_renewing && !(p->features & A640_LEASE_RENEWABLE)) ||
        p->request || p->reply || !a640_native_ufs(before)) {
        printf("adreno-native: invalid mailbox or initial UFS read\n");
        return;
    }
    uint32_t gx = 257;
    PE_parse_boot_argn("a640_gx", &gx, sizeof(gx));
    if (gx != 257) {
        if (gx != 345 || !a640_gx_bounded(mode, touch, renew, p->features)) {
            printf("adreno-native: GX profile refused (bounded read-only native CA only)\n");
            return;
        }
#if CONFIG_QCOM_THERMAL
        if (!hakios_thermal_gx_preflight(hakios_loader_request_stop)) {
            printf("adreno-native: GX diagnostic refused by thermal preflight\n");
            hakios_loader_request_stop();
            return;
        }
#else
        printf("adreno-native: GX diagnostic requires thermal monitoring\n");
        return;
#endif
        v640_native_gx345 = true;
    }
    a640_native_generation = p->generation;
    hakios_rpmh_lock();
    if (touch || v640_native_gx345)
        __atomic_store_n(&a640_native_lease_reset_required, true, __ATOMIC_RELEASE);
    if (!a640_native_request(A640_LEASE_ACQUIRE)) {
        if (touch || v640_native_gx345) {
            printf("adreno-native: ACQUIRE failed with reset required; retaining RPMh lock until cold reset\n");
            adreno640_native_runtime_stop();
        }
        hakios_rpmh_unlock();
        return;
    }
    bool healthy = a640_native_request(A640_LEASE_CHECK);
    if (v640_native_gx345 && (p->cx != 6 || p->mx != 4 || hakios_loader_stop_requested())) {
        printf("adreno-native: GX diagnostic preflight stopped, cx=%u mx=%u\n", p->cx, p->mx);
        adreno640_native_runtime_stop();
    }
    bool completed = mode == 1;
    if (mode >= 2 && healthy) {
        completed = adreno640_native_engine();
        printf("adreno-native: engine completed=%u; backing retained until PSCI\n", (unsigned)completed);
        healthy = a640_native_request(A640_LEASE_CHECK) && healthy;
        /* The successful CP diagnostic retains DMA mappings through reset.
         * Keep the power lease on the same lifetime.
         */
    } else if (mode == 1 && healthy) {
        healthy = a640_native_request(A640_LEASE_RELEASE) && healthy;
    }
    if (v640_native_gx345 && (p->cx != 6 || p->mx != 4 || hakios_loader_stop_requested()))
        healthy = false;
    healthy = a640_native_ufs(after) && !memcmp(before, after, sizeof(before)) && healthy;
    printf("adreno-native: mode=%u ufs-and-owner-verified=%u sha256=", mode, (unsigned)healthy);
    for (unsigned i = 0; i < sizeof(before); ++i)
        printf("%02x", before[i]);
    printf("\n");
    printf("adreno-native: gpu-verified=%u\n", (unsigned)completed);
    if (mode >= 6 && healthy && completed && adreno640_native_adopt()) {
        if (a640_native_renewing && !a640_native_start_renewal()) {
            printf("adreno-native: failed to start lease renewal, requesting orderly stop\n");
            hakios_loader_request_stop();
        }
        printf("adreno-native: runtime adopted touchscreen=%u RPMh handoff serialized\n", touch);
        hakios_rpmh_unlock();
        return;
    }
    if (touch || v640_native_gx345) {
        printf("adreno-native: retained diagnostic failed; RPMh lock retained until cold reset\n");
        adreno640_native_runtime_stop();
    }
    if (mode >= 2 || (!healthy && p->held)) {
        printf("adreno-native: terminal diagnostic; awaiting resident PSCI reset\n");
        for (;;)
            spin_us(1000);
    }
    hakios_rpmh_unlock();
}
