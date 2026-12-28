/* SPDX-License-Identifier: APSL-2.0 */
static bool
v640_ui_arg(const char *key, uint32_t wanted)
{
    uint32_t value = ~wanted;
    return PE_parse_boot_argn(key, &value, sizeof(value)) && value == wanted;
}

/* The renewable UI is distinct from the timer-bounded diagnostic profiles.
 * RX2 keeps the original R/O storage policy and the same CX/MX floors. */
static bool
v640_ui_allowed(uint32_t mode, uint32_t touch, uint32_t features)
{
#if CONFIG_QCOM_THERMAL
    static const struct { const char *key; uint32_t value; } required[] = {
        { "thermal", 2 }, { "touchscreen", 1 }, { "ftm5_probe", 2 },
        { "ftm5_boost", 1 }, { "ftm5_pre_power", 1 }, { "a640_queue", 1 },
        { "gpu_lease_renew", 1 }, { "gpu_lease_secs", 300 }, { "loader_return_after", 0 },
        { "ufs", 2 }, { "ufs_native", 0 }, { "ufs_write", 0 }, { "haptic", 0 },
        { "cpufreq", 0 }, { "ddr", 0 }, { "buttons", 1 }, { "osm_ui", 1 },
#ifdef V640_INTERACTIVE_REPLAY
        { "a640_replay", 1 },
#endif
    };
    if (mode != 7 || touch != 1 || !a640_native_renewing || features != A640_LEASE_RENEWABLE)
        return false;
    for (unsigned i = 0; i < sizeof(required) / sizeof(required[0]); ++i)
        if (!v640_ui_arg(required[i].key, required[i].value))
            return false;
    return true;
#else
    return false;
#endif
}
