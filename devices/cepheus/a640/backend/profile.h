/* SPDX-License-Identifier: APSL-2.0
 * Board fields from HakiOS d4566a48. */
#ifndef CEPHEUS_A640_PROFILE_H
#define CEPHEUS_A640_PROFILE_H
#include <stdbool.h>
#include <stdint.h>
struct a640_debug_codes {
	uint32_t gcc_gpucc, xo_div4_cbcr;
	uint8_t cxo_aon, gx_gfx3d, gx_gmu, ahb, cx_gmu, cxo, hub_cx_int, cb, hub_aon;
};
struct a640_core_speed {
	uint32_t khz, level;
};
#define A640_CORE_SPEEDS             5
struct a640_board {
	const char *name;               /* /arm-io's device_type, as the loader writes it */
	uint32_t gpu, gmu, gpucc, smmu, rscc, cx_misc;  /* where the blocks begin (cx_misc 0: none) */
	uint32_t gcc_pll_vote;          /* the register of the GPU's two GPLL0 votes */
	uint32_t cmd_db;                /* the command database; 0: where AOP's message RAM (0xc3f000c) says */
	uint32_t speed_bin;             /* the fuse byte of the speed bin (sm7325: and the next one; see step 2) */
	bool hub;                       /* the clock controller has the "hub" clocks, CB and the SMMU vote */
	uint32_t ported;                /* the last step made for this phone */
	const char *gmu_fw, *sqe_fw, *zap_mdt, *zap_b02;
	const struct a640_debug_codes *debug;
	uint32_t smmu_size;             /* the SMMU's registers, as long as the device tree has them */
	uint64_t zap_memory;            /* the zap shader's reserved memory (dt: the zap shader's memory-region) */
	uint32_t gmu_dtcm;              /* where the GMU's data memory is to its firmware (step 14) */
	bool gmu_legacy;                /* the older layout of the GMU's addresses: caches beside the TCMs (step 13), and
	                                   the older start: kgsl's registers, "0xbabeface" when it runs (step 15) */
	uint32_t pdc_seq;               /* the PDC's sequencer memory, which we program (step 15); 0: AOP programs the PDC */
	uint32_t gmu_chip;              /* the chip id the GMU's firmware is given: kgsl's chipid with minor and patch in 15:8 */
	const struct a640_core_speed *speeds;
	uint32_t gx_domain;             /* the 3D core's switch's domain register in the GPU clock controller (dt: domain-addr) */
	uint32_t core_mask;             /* the 3D core's stream's mask in the SMMU's table, as the device tree has it (gfx3d_user) */
	/* the 3D core itself (step 20, and what Mesa is told: hakios_gpu_parameter); Linux's a6xx_catalog.c, ubwc_config.c */
	uint32_t chip_id, gmem;         /* dt qcom,chipid; the GPU's own memory */
	uint32_t ubwc_version;          /* of the SoC: 0x30000000 3.0, 0x40000000 4.0 */
	uint32_t highest_bank_bit;
	bool a650_family;               /* Linux's adreno_is_a650_family: hw_apriv, no GMEM range, the 660's chicken bits */
	uint32_t prim_fifo;             /* PC_DBG_ECO_CNTL: the primitive FIFO's thresholds */
	uint32_t ccu_cntl;              /* RB_CCU_CNTL for drawing straight into memory (step 22): Mesa's colour offset, 2 CCUs of
	                                   64K; the 0x4 (concurrent resolve) only for the 650 family, as Mesa had it */
	uint32_t panel_height;          /* the panel's rows: the picture of step 22 is as tall */
};
#endif
