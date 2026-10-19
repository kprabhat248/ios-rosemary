#pragma once
/*
 * Board: Xiaomi Mi A3 / sweet, Qualcomm SM7150 (reference board of ios-sweet).
 * Values from the sweet live FDT (see NOTES.md).
 */

#define BOARD_NAME		"sweet"

/* GICv3 (sysreg interface; memory-mapped distributor/redistributor) */
#define GICD_BASE		0x17a00000UL
#define GICD_SIZE		0x10000UL
#define GICR_BASE		0x17a60000UL
#define GICR_SIZE		0x100000UL
#define GICR_PE_SIZE		0x20000UL
#define VTIMER_INTID		19	/* DT: <GIC_PPI 3 ...>, not the usual 27 */
#define PTIMER_INTID		18	/* DT: <GIC_PPI 2 ...> */

/* Splash framebuffer: reserved-memory cont_splash_region (video mode, ABL
 * leaves RDMA scanning it out — painting is immediately visible). */
#define FB_BASE			0x9c000000UL
#define FB_W			1080
#define FB_H			2400
#define FB_STRIDE		(FB_W * 4)	/* a8r8g8b8, matches mainline simplefb */

/* Internal UFS host (ufshc@1d84000 "ufs_mem"); QEMU virt has none */
#define UFS_BASE		0x01d84000UL

/* Reset path: Qualcomm IMEM restart_reason + PSHOLD (see shim.c reset()) */
#define IMEM_RESTART_REASON	0x146aa65cUL	/* qcom,msm-imem restart_reason@65c */
#define RESTART_BOOTLOADER	0x77665500U
#define PSHOLD			0x0c264000UL
