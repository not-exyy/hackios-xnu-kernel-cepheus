/* SPDX-License-Identifier: APSL-2.0
 * Cepheus row from donor d4566a48, drivers/gpu/hakios.adreno.c:211-286.
 * The speeds are historical inventory. The runtime HFI builder uses the stock OPP table. */
static const struct a640_debug_codes cepheus_debug = { 0x162, 0x43008, 0x0a, 0x0b, 0x0f, 0x10, 0x18, 0x19, 0, 0, 0 };
static const struct a640_core_speed cepheus_speeds[A640_CORE_SPEEDS] = { { 0, 0 }, { 315000, 48 }, { 405000, 64 }, { 495000, 96 },
	{ 585000, 144 } };

static const struct a640_board cepheus = { "cepheus", 0x02c00000, 0x02c6a000, 0x02c90000, 0x02ca0000, 0x02c6a000 + 0x23000, 0, 0x52004, 0, 0x133, false,
	  22, "a640_gmu.bin", "a630_sqe.fw", "a640_zap.mdt", "a640_zap.b02", &cepheus_debug, 0x10000,
	  0x98f15000, 0x40000, true, 0x0b490000, 0x06040100,    /* dt: kgsl-smmu@0x02ca0000; pil_gpu_region;
	                                                           kgsl_gmu_pdc_seq; qcom,chipid 0x06040001 */
	  cepheus_speeds, 0x1508, 0x401,        /* dt: gpu_gx_gdsc domain-addr 0x2c91508; gfx3d_user iommus <0x00 0x401> */
	  0x06040001, 1024 * 1024, 0x30000000, 15, false, 0x00180000,    /* sm8150: ubwc_3_0_hbb15 */
	  0x10000000, 2340 };
