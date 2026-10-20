#pragma once
/*
 * Board: Xiaomi Redmi Note 10S (secret/rosemary), MediaTek MT6785 Helio G95.
 * Every value confirmed against the live FDT pulled in M0
 * (research/M0-CONFIRMED.md) unless marked otherwise.
 */

#define BOARD_NAME		"rosemary"

/* GICv3: interrupt-controller@c000000 (reg GICD 0xc000000+0x40000,
 * GICR 0xc040000+0x200000). Redistributor frames are the standard 0x20000. */
#define GICD_BASE		0x0c000000UL
#define GICD_SIZE		0x40000UL
#define GICR_BASE		0x0c040000UL
#define GICR_SIZE		0x200000UL
#define GICR_PE_SIZE		0x20000UL
/* DT: timers <GIC_PPI 11/14> -> INTID 27/30 (standard ARM numbering; the
 * DT's ppi-interrupt-parent is the GIC node itself). */
#define VTIMER_INTID		27
#define PTIMER_INTID		30

/* Framebuffer: LK patches atag,videolfb into /chosen (fb_base_l/h). Geometry
 * from the kernel's own mtkfb_check_var: x_virt=1088 -> stride 4352,
 * y_virt=4800 (double buffered) inside vramSize 0x17e8000. The console
 * re-reads fb_base at runtime from the FDT; these are the fallback.
 * Attempt #16 proved what the panel really scans while LK's display engine
 * is alive: 0x7bd20000 (the lk-logo layer, "mt_disp_config_fb_layer,
 * addr = 0x7bd20000", pitch 4352) — the atag fb (0x7e605000) and LK's
 * decompressed logo buffer (0x7a320000) are NOT scanned. Kept as the
 * fallback dump too; dump_fdt no longer rebinds. */
#define FB_BASE			0x7bd20000UL
#define FB_W			1080
#define FB_H			2400
#define FB_STRIDE		4352	/* 1088 * 4 (kernel log, M0) */
#define FB_VRAM			0x17e8000UL

/* Internal UFS host: ufshci@11270000 "mediatek,mt8183-ufshci", reg size
 * 0x2300. Whether LK leaves HCE/HCS up is an M1 question (probe is
 * read-only in ufs.c). */
#define UFS_BASE		0x11270000UL

/* Mali-G76 MC4 (dtb compatible says arm,mali-valhall — vendor quirk).
 * M1 probe is read-only: GPU_ID-ish words, no register writes. */
#define MALI_BASE		0x13040000UL

/* AP UART0 (serial@11002000, "mediatek,mt6577-uart"): early console. baud
 * clock = topckgen uart_sel, default parent clk26m (clk-mt6785.c); bus gate
 * = infracfg_ao UART0_CG, setclr SET@+0x80 shift 22 (GATE_INFRA0 list). */
#define UART_BASE		0x11002000UL
#define UART_CLK		26000000U
#define UART_CG_SET		0x10001080UL	/* clock-reset-controller@10001000 */
#define UART_CG_STA		0x10001090UL
#define UART_CG_BIT		22

/* MT6359 keypad matrix behind the AP KPD block (kp@10010000, "mediatek,kp",
 * SPI 75) — power key + volume keys arrive here (M0 recon; driver in M3). */
#define KPD_BASE		0x10010000UL

/* No IMEM restart_reason / PSHOLD on MTK: reset() falls through to PSCI
 * SYSTEM_RESET only (top-RGU). Defining neither macro is the signal. */
