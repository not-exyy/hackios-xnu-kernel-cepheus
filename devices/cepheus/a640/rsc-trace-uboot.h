/* SPDX-License-Identifier: MIT */
/* Included by the isolated SM8150 RO U-Boot diagnostic build. */
#include <efi_loader.h>
#include <cepheus-rsc-trace.h>
#ifdef CEPHEUS_RSC_PREFLIGHT
#include <power/regulator.h>
#include <soc/qcom/cmd-db.h>
#endif

#define CEPHEUS_DRV2_BASE 0x18220000ul
#define RSC_EFI_GUID(...) EFI_GUID(__VA_ARGS__)

static struct cepheus_rsc_trace rsc_early = {
    .magic = CEPHEUS_RSC_MAGIC,
    .size = sizeof(struct cepheus_rsc_trace),
#ifdef CEPHEUS_RSC_LEASE
    .lease_abi = CEPHEUS_RSC_LEASE_ABI,
#endif
};
static struct cepheus_rsc_trace *rsc_trace = &rsc_early;
#ifdef CEPHEUS_RSC_PREFLIGHT
static bool rsc_preflight;
#endif

void cepheus_rsc_sample(enum cepheus_rsc_point point)
{
    if (!ofnode_device_is_compatible(ofnode_root(), "xiaomi,cepheus"))
        return;
    struct cepheus_rsc_sample *sample = &rsc_trace->sample[point];
    if (sample->present)
        return;

    void __iomem *base = (void __iomem *)CEPHEUS_DRV2_BASE;
    sample->id = readl(base + RSC_DRV_ID);
    sample->geometry = readl(base + 0xc);
    const u32 *regs = rpmh_rsc_reg_offset_ver_2_7;
    unsigned major = (sample->id >> MAJOR_VER_SHIFT) & MAJOR_VER_MASK;
    if (major == 3)
        regs = rpmh_rsc_reg_offset_ver_3_0;
    unsigned nr = (sample->geometry >> (DRV_NUM_TCS_SHIFT * 2)) & DRV_NUM_TCS_MASK;
    unsigned ncpt = (sample->geometry >> DRV_NCPT_SHIFT) & DRV_NCPT_MASK;
    /* The resident driver selects its 2.7 offsets for ID 0x00010700. */
    if ((sample->id != 0x00010700 && major != 2 && major != 3) || nr != 8 || ncpt != 16) {
        sample->present = 2;
        return;
    }

    /* The pinned control DTB places the two ACTIVE TCS at indices 0 and 1. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned n = 0; n < 2; ++n) {
            void __iomem *tcs = base + 0xd00 + regs[RSC_DRV_TCS_OFFSET] * n;
            uint32_t status = readl(tcs + regs[RSC_DRV_STATUS]);
            uint32_t enable = readl(tcs + regs[RSC_DRV_CMD_ENABLE]);
            if (!pass) {
                sample->status[n] = status;
                sample->enable[n] = enable;
            } else {
                sample->end_status[n] = status;
                sample->end_enable[n] = enable;
            }
        }
    }
    sample->present = 1;
}

efi_status_t cepheus_rsc_publish(void)
{
    static const efi_guid_t guid = RSC_EFI_GUID(CEPHEUS_RSC_GUID_FIELDS);
    struct cepheus_rsc_trace *published;

    cepheus_rsc_sample(RSC_EFI);
    if (!rsc_trace->sample[RSC_EFI].present)
        return EFI_SUCCESS;
#ifdef CEPHEUS_RSC_PREFLIGHT
    if (rsc_trace->sample[RSC_EFI].present == 1 && !rsc_trace->triggers &&
        !rsc_trace->preflight_calls) {
        struct udevice *regulator;
        rsc_preflight = true;
        int rc = regulator_get_by_platname("pm8150_l2a_3p1", &regulator);
        if (!rc) {
            rsc_trace->preflight_expected_addr = cmd_db_read_addr("ldoa2");
            rc = regulator_get_value(regulator);
        }
        rsc_preflight = false;
        rsc_trace->preflight_result = rc;
    }
#endif
    efi_status_t status = efi_allocate_pool(EFI_BOOT_SERVICES_DATA, sizeof(*published), (void **)&published);
    if (status != EFI_SUCCESS)
        return status;
    *published = *rsc_trace;
    status = efi_install_configuration_table(&guid, published);
    if (status != EFI_SUCCESS) {
        efi_free_pool(published);
        return status;
    }
    rsc_trace = published;
    return EFI_SUCCESS;
}
