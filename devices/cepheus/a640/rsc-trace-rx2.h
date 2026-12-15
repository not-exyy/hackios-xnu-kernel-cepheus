/* SPDX-License-Identifier: MIT */
#include "rsc-trace.h"
#define RSC_EFI_GUID_FIELDS(a, b, c, ...) {a, b, c, {__VA_ARGS__}}
#define RSC_EFI_GUID(...) RSC_EFI_GUID_FIELDS(__VA_ARGS__)

static struct cepheus_rsc_trace *
rsc_trace_table(void)
{
    static const efi_guid guid = RSC_EFI_GUID(CEPHEUS_RSC_GUID_FIELDS);
    struct cepheus_rsc_trace *found = NULL;

    if (!PLAT || !str_eq(PLAT->name, "cepheus") || running_live ||
        cores_left_on || ST->nr_tables > 128 || !ST->tables)
        return NULL;
    for (uint64_t n = 0; n < ST->nr_tables; ++n) {
        if (memcmp(&ST->tables[n].guid, &guid, sizeof(guid)))
            continue;
        if (found || !ST->tables[n].table)
            return NULL;
        found = ST->tables[n].table;
    }
    if (!found || ((uintptr_t)found & 3) || found->magic != CEPHEUS_RSC_MAGIC ||
        found->size != sizeof(*found))
        return NULL;
    return found;
}

static void
rsc_trace_export(void)
{
    static struct cepheus_rsc_trace saved;
    staged_data = NULL;
    staged_len = 0;
    const struct cepheus_rsc_trace *found = rsc_trace_table();
    if (!found) {
        fb_reply("FAIL", "missing or invalid DRV2 trace");
        return;
    }
    saved = *found;
    staged_data = (const char *)&saved;
    staged_len = sizeof(saved);
    fb_reply("OKAY", "DRV2 trace");
}
