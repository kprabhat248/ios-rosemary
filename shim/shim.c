/*
 * Boot shim diagnostics: one boot answers the questions that decide the XNU
 * port (same ladder on both boards, constants from board.h):
 *   - CPU feature registers (16K granule, GIC sysreg interface)
 *   - PSCI/SMCCC version and which PSCI calls the firmware offers
 *   - SMP: PSCI CPU_ON for the secondaries, each reports its MPIDR
 *   - GICv3 Group 1 IRQ from the virtual timer (INTID 19 on Qualcomm,
 *     27 on MTK — board header decides)
 *   - the SWEETXNU payload in the bootloader ramdisk, if present, boots XNU
 * Any unexpected exception paints a blue panic screen.
 */
#include <stdint.h>
#include "console.h"
#include "mmu.h"
#include "loader.h"
#include "ufs.h"
#include "fdt.h"
#include "uart.h"
#include "cache.h"

#define GICR_TYPER		0x08
#define GICR_WAKER		0x14
#define GICR_SGI		0x10000
#define GICR_IGROUPR0		(GICR_SGI + 0x080)
#define GICR_ISENABLER0		(GICR_SGI + 0x100)
#define GICR_ICENABLER0		(GICR_SGI + 0x180)
#define GICR_IPRIORITYR		(GICR_SGI + 0x400)
#define GICR_ISPENDR0		(GICR_SGI + 0x200)
#define GICR_ISACTIVER0		(GICR_SGI + 0x300)
#define GICR_ICFGR1		(GICR_SGI + 0xc04)
#define SGI_INTID		1

#define PSCI_VERSION		0x84000000UL
#define PSCI_CPU_SUSPEND	0xc4000001UL
#define PSCI_CPU_OFF		0x84000002UL
#define PSCI_CPU_ON		0xc4000003UL
#define PSCI_MIGRATE_INFO_TYPE	0x84000006UL
#define PSCI_SYSTEM_RESET	0x84000009UL
#define PSCI_FEATURES		0x8400000aUL
#define PSCI_SYSTEM_SUSPEND	0xc400000eUL
#define PSCI_SYSTEM_RESET2	0xc4000012UL
#define SMCCC_VERSION		0x80000000UL

#define NR_CPUS			8

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " r ", %0" : : "r"((uint64_t)(v)))
#define isb() __asm__ volatile("isb" ::: "memory")

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline uint64_t rd64(uintptr_t a) { return *(volatile uint64_t *)a; }
static inline void wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void wr8(uintptr_t a, uint8_t v) { *(volatile uint8_t *)a = v; }

extern char secondary_entry[];

static const char *stage;	/* set at runtime: no absolute pointers in data */
static volatile uint64_t sec_mpidr[NR_CPUS];
static volatile uint64_t sec_probe[4];	/* CPU1 redistributor write test */
static volatile uint32_t irq_count, irq_other, irq_last;
static volatile int irq_src;

/* ICC_SGI1R_EL1 value targeting the calling core only. */
static uint64_t sgi_self(unsigned id)
{
	uint64_t m = rsr("mpidr_el1");
	return ((m >> 16) & 0xff) << 32 |	/* Aff2 */
	       ((m >> 8) & 0xff) << 16 |	/* Aff1 */
	       (uint64_t)id << 24 |
	       (1U << (m & 0xf));		/* target list: Aff0 */
}

static uint64_t smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile("smc #0"
			 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
			 :
			 : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
			   "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static uint64_t now(void)
{
	isb();
	return rsr("cntpct_el0");
}

static void delay_ms(unsigned ms)
{
	uint64_t end = now() + rsr("cntfrq_el0") / 1000 * ms;
	while (now() < end)
		;
}

static void __attribute__((noreturn)) reset(unsigned after_s)
{
	con_skip();
	con_str("RESET", after_s > 20 ? "in 40s" : "in 20s");
	delay_ms(after_s * 1000);
#ifdef IMEM_RESTART_REASON	/* Qualcomm: mark "bootloader" reason first */
	wr32(IMEM_RESTART_REASON, RESTART_BOOTLOADER);
	__asm__ volatile("dsb sy" ::: "memory");
#endif
	smc(PSCI_SYSTEM_RESET, 0, 0, 0);
#ifdef PSHOLD			/* Qualcomm PSCI-less fallback */
	wr32(PSHOLD, 0);
#endif
	for (;;)
		__asm__ volatile("wfe");
}

/* ---- exceptions ---- */

static void irq_handler(void)
{
	uint64_t iar = rsr("icc_iar1_el1");
	uint32_t id = iar & 0xffffff;

	if (id >= 1020 && id <= 1023)
		return;	/* spurious */
	irq_last = id;
	if (id == (uint32_t)irq_src)
		irq_count++;
	else
		irq_other++;
	if (id == VTIMER_INTID)
		wsr("cntv_tval_el0", rsr("cntfrq_el0") / 100);	/* 10 ms */
	else if (id == PTIMER_INTID)
		wsr("cntp_tval_el0", rsr("cntfrq_el0") / 100);
	wsr("icc_eoir1_el1", iar);
	isb();
}

void exc_handler(uint64_t slot, uint64_t *regs)
{
	if (slot == 5) {	/* IRQ from current EL, SPx */
		irq_handler();
		return;
	}
	/* v29: persist the trap BEFORE painting anything (the console may be
	 * exactly what died). The next boot's MPREV then carries PC/ESR/FAR
	 * even when nothing showed on screen: a=ELR, b=ESR, c=FAR. */
	ufs_mark(0x1B, rsr("elr_el1"), rsr("esr_el1"), rsr("far_el1"));
	con_clear(BLUE);
	/* if/else rather than a switch: clang folds a switch over string
	 * constants into a .rodata pointer table (ABS64) unless
	 * -switch-to-lookup=false (build.sh) stops it — such a table would
	 * hold link-time VAs in a load-anywhere image. The build's ABS64
	 * check gates either way. */
	if ((slot & 3) == 0)
		con_str("PANIC", "SYNC");
	else if ((slot & 3) == 1)
		con_str("PANIC", "IRQ");
	else if ((slot & 3) == 2)
		con_str("PANIC", "FIQ");
	else
		con_str("PANIC", "SERROR");
	con_hex2("SLOT", "n=", slot, "cpu=", rsr("mpidr_el1"));
	con_str("STAGE", stage);
	con_hex("ESR", rsr("esr_el1"));
	con_hex("ELR", rsr("elr_el1"));
	con_hex("FAR", rsr("far_el1"));
	con_hex("SPSR", rsr("spsr_el1"));
	con_hex("X0", regs[0]);
	con_hex("X1", regs[1]);
	con_hex("X30", regs[29]);	/* stashed lr is just above the frame */
	/* v29: the PC in giant digits — camera-legible when the phone wears
	 * the fb on the composite (rows 40.. are the heartbeat band). */
	con_big_hex(rsr("elr_el1"), 8, WHITE, BLACK);
	reset(40);
}

/* ---- SMP ---- */

static uintptr_t find_gicr(void);

void secondary_main(uint64_t idx)
{
	sec_mpidr[idx] = rsr("mpidr_el1") | (1ULL << 63);
	if (idx == 1) {
		uintptr_t r = find_gicr();
		if (r) {
			sec_probe[0] = rd32(r + GICR_IGROUPR0);
			wr32(r + GICR_IGROUPR0, 0xffffffff);
			sec_probe[1] = rd32(r + GICR_IGROUPR0);
			wr8(r + GICR_IPRIORITYR + 19, 0xa0);
			sec_probe[2] = rd32(r + GICR_IPRIORITYR + 16);
		}
		sec_probe[3] = r ? 1 : 0xdead;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	smc(PSCI_CPU_OFF, 0, 0, 0);
}

static void __attribute__((unused)) test_smp(void)
{
	stage = "smp";
	uint64_t self = rsr("mpidr_el1") & 0xffffff;
	int64_t ret[NR_CPUS];

	for (int i = 1; i < NR_CPUS; i++)
		ret[i] = smc(PSCI_CPU_ON, (uint64_t)i << 8, (uintptr_t)secondary_entry, i);
	delay_ms(500);
	for (int i = 1; i < NR_CPUS; i++) {
		char label[] = "CPU0";
		label[3] = '0' + i;
		if (((uint64_t)i << 8) == self)
			con_str(label, "is boot cpu");
		else
			con_hex2(label, "ret=", (uint32_t)ret[i], "mpidr=",
				 (uint32_t)sec_mpidr[i] | (sec_mpidr[i] ? 0 : 0xdead0000));
	}
}

/* ---- GIC + timer ---- */

static uintptr_t find_gicr(void)
{
	uint64_t aff = rsr("mpidr_el1");
	uint32_t want = (aff & 0xffffff) | ((aff >> 8) & 0xff000000);

	for (uintptr_t off = 0; off < GICR_SIZE; off += GICR_PE_SIZE) {
		uint64_t typer = rd64(GICR_BASE + off + GICR_TYPER);
		if ((uint32_t)(typer >> 32) == want)
			return GICR_BASE + off;
		if (typer & (1 << 4))	/* Last */
			break;
	}
	return 0;
}

static void gicd_wait_rwp(void)
{
	for (int i = 0; i < 1000000 && (rd32(GICD_BASE) & (1U << 31)); i++)
		;
}

/* Run one interrupt source for ~300 ms and report what the GIC saw. */
static void irq_window(const char *label, uintptr_t r, int src)
{
	uint64_t f = rsr("cntfrq_el0");
	uint32_t pend = 0, act = 0, isr = 0, hppi = 0x3ff, ist = 0;

	irq_count = irq_other = 0;
	irq_last = 0x3ff;
	irq_src = src;
	if (src == VTIMER_INTID) {
		wsr("cntv_tval_el0", f / 100);
		wsr("cntv_ctl_el0", 1);
	} else if (src == PTIMER_INTID) {
		wsr("cntp_tval_el0", f / 100);
		wsr("cntp_ctl_el0", 1);
	}
	isb();
	/* sample state with IRQs still masked, after the first period */
	uint64_t t = now() + f / 50;
	while (now() < t)
		;
	if (src == SGI_INTID)
		wsr("icc_sgi1r_el1", sgi_self(SGI_INTID));
	isb();
	ist = src == PTIMER_INTID ? rsr("cntp_ctl_el0") : rsr("cntv_ctl_el0");
	pend = rd32(r + GICR_ISPENDR0);
	act = rd32(r + GICR_ISACTIVER0);
	isr = rsr("isr_el1");
	hppi = rsr("icc_hppir1_el1");

	__asm__ volatile("msr daifclr, #2" ::: "memory");
	t = now() + f * 3 / 10;
	/* SGI: one already sent above, send 9 more 10 ms apart -> expect 10 */
	uint64_t next = now() + f / 100;
	for (int sent = 1; now() < t;)
		if (src == SGI_INTID && sent < 10 && now() >= next) {
			wsr("icc_sgi1r_el1", sgi_self(SGI_INTID));
			isb();
			sent++;
			next += f / 100;
		}
	__asm__ volatile("msr daifset, #2" ::: "memory");
	wsr("cntv_ctl_el0", 0);
	wsr("cntp_ctl_el0", 0);
	isb();

	con_hex2(label, "irqs=", irq_count, "other=", irq_other);
	con_hex2(" pre", "pend=", pend, "act=", act);
	con_hex2(" pre", "isr=", isr, "hppi=", hppi);
	con_hex2(" pre", "tctl=", ist, "last=", irq_last);
}

static void test_gic(void)
{
	stage = "gic sre";
	uint64_t sre = rsr("icc_sre_el1");
	if (!(sre & 1)) {
		wsr("icc_sre_el1", sre | 1);
		isb();
	}
	if (!(rsr("icc_sre_el1") & 1)) {
		con_str("GIC", "no sysreg iface, skip");
		return;
	}

	stage = "gic dist";
	uint32_t dctlr = rd32(GICD_BASE);
	/* Non-secure view (DS=0): bit0 EnableGrp1, bit1 EnableGrp1A, bit4 ARE_NS; Linux writes 0x13 */
	wr32(GICD_BASE, dctlr | 0x13);
	gicd_wait_rwp();
	con_hex2("GICD", "was=", dctlr, "now=", rd32(GICD_BASE));

	stage = "gic redist";
	uintptr_t r = find_gicr();
	if (!r) {
		con_str("GICR", "not found");
		return;
	}
	uint32_t waker = rd32(r + GICR_WAKER);
	if (waker & 2) {
		wr32(r + GICR_WAKER, waker & ~2U);
		for (int i = 0; i < 100000 && (rd32(r + GICR_WAKER) & 4); i++)
			;
	}
	con_hex2("GICR", "base=", r, "waker=", rd32(r + GICR_WAKER));

	stage = "gic config";
	uint32_t grp = rd32(r + GICR_IGROUPR0);
	wr32(r + GICR_IGROUPR0, 0xffffffff);	/* NS view: secure bits are WI */
	uint32_t en_before = rd32(r + GICR_ISENABLER0);
	uint32_t pri_before = rd32(r + GICR_IPRIORITYR + 16);	/* INTIDs 16..19 */
	for (int id = 0; id < 32; id++)
		wr8(r + GICR_IPRIORITYR + id, 0xa0);
	wr32(r + GICR_ISENABLER0, (1U << VTIMER_INTID) | (1U << PTIMER_INTID) | (1U << SGI_INTID));
	con_hex2("ENABLE", "was=", en_before, "now=", rd32(r + GICR_ISENABLER0));
	(void)grp;
	(void)pri_before;

	uint64_t ctlr = rsr("icc_ctlr_el1");
	wsr("icc_ctlr_el1", ctlr & ~2ULL);	/* EOImode 0: EOIR also deactivates */
	wsr("icc_pmr_el1", 0xf0);
	wsr("icc_bpr1_el1", 0);
	wsr("icc_igrpen1_el1", 1);
	isb();
	con_hex2("ICC", "ctlr=", ctlr, "grpen1=", rsr("icc_igrpen1_el1"));

	stage = "gic vtimer";
	irq_window("VTIMER", r, VTIMER_INTID);
	stage = "gic sgi";
	irq_window("SGI1", r, SGI_INTID);
	wr32(r + GICR_ICENABLER0, 0xffffffff);
	isb();
}

/* ---- main (sweet) ---- */
#if !defined(BOARD_ROSEMARY)

static void __attribute__((unused)) psci_line(const char *label, uint64_t fn)
{
	con_hex2(label, "feat=", smc(PSCI_FEATURES, fn, 0, 0), 0, 0);
}

static uint64_t scratch[8192];	/* 64KB, lives in our (later cacheable) image */

static uint64_t ticks_fill(uint32_t c)
{
	uint64_t t = now();
	con_clear(c);
	return now() - t;
}

static uint64_t ticks_mem(void)
{
	uint64_t t = now();
	for (int pass = 0; pass < 16; pass++)
		for (int i = 0; i < 8192; i++)
			scratch[i] = scratch[i] * 3 + i;
	return now() - t;
}

static uint32_t __attribute__((unused)) to_us(uint64_t ticks)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return ticks * 1000000 / f;	/* CNTFRQ_EL0: 19.2 MHz sweet, 13 MHz MT6785 */
}

void shim_main(uint64_t dtb)
{
	struct mmu_info mi;

	/* An xnu payload in the ramdisk means: boot it (MMU stays off). */
	stage = "loader";
	con_clear(RED);
	con_str("SHIM", "sweet milestone 4: xnu loader");
	con_skip();
	const char *why = loader_boot(dtb);
	con_str("LOADER", why);
	con_skip();

	/* No payload: probe the internal UFS while the MMU is still off. */
	stage = "ufs";
	test_ufs();
	con_skip();
	/* Keep the probe results on screen (later tests clear it); reset after 3 min. */
	con_str("UFS", "probe done, reset in ~3 min");
	delay_ms(180000);
	reset(20);

	stage = "fill off";
	uint64_t fill_off = ticks_fill(RED);
	uint64_t mem_off = ticks_mem();

	stage = "mmu enable";
	int rc = mmu_enable(&mi);

	stage = "fill on";
	uint64_t fill_on = rc ? 0 : ticks_fill(RED);
	uint64_t mem_on = rc ? 0 : ticks_mem();
	if (rc)
		con_clear(RED);

	con_str("SHIM", "sweet milestone 3");
	con_skip();
	con_hex2("DTB", "at=", dtb, "magic=", dtb ? __builtin_bswap32(rd32(dtb)) : 0);
	con_hex2("IMAGE", "lo=", mi.img_lo, "hi=", mi.img_hi);
	con_hex2("MMU", "rc=", rc, "l3=", mi.n_l3);
	con_hex2("TTBR0", "pa=", mi.ttbr, "pa_hi=", mi.ttbr >> 32);
	con_hex("SCTLR0", mi.sctlr_before);
	con_hex("SCTLR1", mi.sctlr_after);
	con_hex("TCR", rsr("tcr_el1"));
	con_hex2("PARANGE", "mmfr0=", rsr("id_aa64mmfr0_el1") & 0xf, "tg16=", (rsr("id_aa64mmfr0_el1") >> 20) & 0xf);
	con_skip();
	con_hex("PAR img", mmu_probe((uintptr_t)shim_main));
	con_hex("PAR fb", mmu_probe(FB_PHYS + 0x1000));
	con_hex("PAR gic", mmu_probe(GICD_BASE));
	con_hex("PAR 12G", mmu_probe(0x300000000UL));
	con_skip();
	con_hex2("FILL us", "off=", to_us(fill_off), "on=", to_us(fill_on));
	con_hex2("MEM us", "off=", to_us(mem_off), "on=", to_us(mem_on));
	con_skip();

	stage = "psci";
	con_hex2("PSCI", "ver=", smc(PSCI_VERSION, 0, 0, 0), "smccc=", smc(SMCCC_VERSION, 0, 0, 0));
	con_skip();
	test_gic();

	stage = "done";
	reset(40);
}

#else /* BOARD_ROSEMARY */

/* ---- main (rosemary M1: paint, dump, probe, heartbeat) ---- */

/* MTK TOPRGU @0x10007000 — ground truth from the binaries (attempt #7):
 *  - the PRELOADER leaves the AP watchdog DISABLED before LK (mtk_wdt_mode_config:
 *    MODE = 0x22000000 = WDT key with EN=0; kick-writes 0x1971 into RST @0x08,
 *    all 32-bit str) — decoded from preloader.bin at 0x37c00-0x38570;
 *  - LK (lk_a.img disassembled, 325k instructions) touches TOPRGU *never* — the
 *    recovery-dmesg "Watchdog enabled (timeout=31 sec)" line is the KERNEL's
 *    own mtk-wdt probe at 1.2 s, not inherited arming;
 *  - so at shim entry the TOPRGU timer is OFF, and the ~10-12 s post-jump bite
 *    that truncates every attempt (#4-#6, identical regardless of kick schedule)
 *    comes from the other watchdog the kernel feeds: the SPM/PCM one, re-armed
 *    by SMC — kernel spm_suspend.c: "set 30 seconds for PCM_WDT during AP to
 *    ATF" = SMC_CALL(ARGS, SPM_ARGS_PCM_WDT, 1, 30) on
 *    MTK_SIP_KERNEL_SPM_ARGS = 0xC200022A (aarch64 SIP id, mtk_secure_api.h),
 *    and disarmed on suspend exit with (8, 0, 0). Our shim never made that
 *    call, so the secure timer expired with nobody feeding it. */
static void spm_wdt_rearm(void)
{
	smc(0xC200022AUL, 8, 1, 30);	/* SPM_ARGS_PCM_WDT=8, enable, 30 s */
}

/* ---- PDM backchannel (attempt #9): the shim has no writeable channel
 * (UFS writes never land) — but 0x4d010000 is LK's "persistent ram zone"
 * (112130 B), holds the last kernel boot log and provably survives the
 * ~19-20 s reset cycles (~40 min of them, `fastboot oem lkmsg` still
 * prints it). LK never writes there, so the shim does: ASCII-hex rows in
 * each cycle's own slot, then one `fastboot oem lkmsg` after a fastboot
 * catch recovers the whole per-cycle timeline of PCM_WDT/TOPRGU state.
 *
 * Layout: zone [0x4d010000 .. 0x4d01b642); the top 0x1600 B (0x4d01a000..
 * 0x4d01b600) is 22 slots of 256 B, slot c ascending; each slot 256 B =
 * rows 0..3 of 64 chars:
 *   "SV9" cycle(2) stage(2) fail(2) tick(8) pcmwdt(8) wdtout(8)
 *        toprgu(8) nonrst0(8) extra(8) cycle_again(6) '!' -> 64 chars.
 * tick/timebase: cntvct 13 MHz. Per-cycle count reconstructed from the
 * inline cycle stamps. */
#define PDM_ZONE	0x4d010000UL
#define PDM_SLOTS	22
#define PDM_SLOT0	(PDM_ZONE + 0x1a000UL)
static uint32_t pdm_cycle;	/* runs across resets, seeded from DRAM */

static void pdm_hexn(char *p, uint64_t v, int n)
{
	for (int i = 0; i < n; i++)
		p[i] = "0123456789ABCDEF"[(v >> ((n - 1 - i) * 4)) & 0xf];
}

static void pdm_row(int stage, int fail, uint64_t extra)
{
	void *slot = (void *)(PDM_SLOT0 + 0x100UL * (pdm_cycle % PDM_SLOTS));
	int row = stage & 3;
	uint64_t *end = (uint64_t *)((char *)slot + 64 * row);
	char buf[64];
	int tick_i = 9, wdt_i = 17, wdto_i = 25, toprgu_i = 33, nonrst_i = 41, extra_i = 49, cycle_i = 57;
	uint64_t t;

	buf[0] = 'S'; buf[1] = 'V'; buf[2] = '9';
	pdm_hexn(buf + 3, pdm_cycle, 2);
	pdm_hexn(buf + 5, stage, 2);
	pdm_hexn(buf + 7, fail, 2);
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t));
	pdm_hexn(buf + tick_i, t, 8);
	/* PCM_WDT_VAL (0x10006024), PCM_WDT_OUT (0x1000612c) */
	pdm_hexn(buf + wdt_i, *(volatile uint32_t *)0x10006024UL, 8);
	pdm_hexn(buf + wdto_i, *(volatile uint32_t *)0x1000612cUL, 8);
	pdm_hexn(buf + toprgu_i, *(volatile uint32_t *)0x10007000UL, 8);
	pdm_hexn(buf + nonrst_i, *(volatile uint32_t *)0x10007020UL, 8);
	pdm_hexn(buf + extra_i, extra, 8);
	pdm_hexn(buf + cycle_i, pdm_cycle, 6);
	buf[63] = '!';
	for (int i = 0; i < 8; i++)
		end[i] = *(uint64_t *)(buf + i * 8);
	cache_cleaninv((void *)end, 64);
}

static void pdm_cycle_begin(void)
{
	/* The slot's last field carries its own cycle stamp, so the newest
	 * cycle wins no matter where the shim last booted. Drop the whole
	 * slot band from cache first: read fresh DRAM, not stale lines
	 * that survived in cache across the reset. */
	cache_cleaninv((void *)PDM_SLOT0, 256UL * PDM_SLOTS);
	uint32_t best = 0; int found = 0;
	for (int i = 0; i < PDM_SLOTS; i++) {
		volatile char *slot = (volatile char *)(PDM_SLOT0 + 0x100UL * i);
		if (slot[0] == 'S' && slot[1] == 'V' && slot[2] == '9') {
			uint32_t c = 0;
			for (int j = 57; j < 63; j++) {
				char ch = slot[j];
				c = (ch <= '9') ? c * 16 + (unsigned)(ch - '0')
					: (ch >= 'A' && ch <= 'F') ? c * 16 + (unsigned)(ch - 'A' + 10)
					: c;
			}
			if (!found || c > best) { best = c; found = 1; }
		}
	}
	pdm_cycle = found ? best + 1 : 0;
	void *slot = (void *)(PDM_SLOT0 + 0x100UL * (pdm_cycle % PDM_SLOTS));
	for (volatile uint64_t *p = slot; p < (volatile uint64_t *)((char *)slot + 256); p++)
		*p = 0;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* TOPRGU kick: 32-bit store with the RST key, exactly like the preloader's
 * own kick instruction sequence (str 0x1971 -> [0x10007008]). Harmless while
 * the TOPRGU is off; kept because it can only ever help. */
static void wdt_kick(void)
{
	*(volatile uint32_t *)0x10007008UL = 0x1971;
}


/* Format probe band drawn before any text: left four squares are
 * 0xAARRGGBB words (sweet's convention), right four are the byte-swapped
 * words. One photo of the top strip picks the format for good: correct
 * reading is R G B Y | (swapped R G B Y). */
static void con_colorbars(void)
{
	static const uint32_t col[4] = { RED, GREEN, BLUE, YELLOW };
	const int size = 96, x0 = 24, gap = 8;

	for (int i = 0; i < 4; i++) {
		for (int y = 8; y < 8 + size; y++) {
			volatile uint32_t *line = con_fb + y * (con_stride / 4);
			for (int x = 0; x < size; x++) {
				line[x0 + i * (size + gap) + x] = col[i];
				line[x0 + (4 + i) * (size + gap) + 40 + x] =
					__builtin_bswap32(col[i]);
			}
		}
	}
	con_set_top(8 + size + 16);
}

/* Everything LK patched into /chosen — the M0 open questions, live. */
static void dump_fdt(uintptr_t dtb)
{
	uint64_t lo = 0, hi = 0, v = 0;
	char buf[160];

	con_hex2("DTB", "at=", (uint32_t)dtb, "hi=", (uint32_t)(dtb >> 32));
	con_hex2("DTB", "magic=", dtb ? __builtin_bswap32(*(volatile uint32_t *)dtb) : 0,
		  0, 0);

	if (fdt_chosen_u64(dtb, "atag,videolfb-fb_base_l", &lo) &&
	    fdt_chosen_u64(dtb, "atag,videolfb-fb_base_h", &hi)) {
		uint64_t base = lo | (hi << 32);
		con_hex2("FBATAG", "base=", (uint32_t)base, "hi=", (uint32_t)(base >> 32));
		/* Attempt #16: do NOT rebind. The panel scans the lk-logo
		 * fb (now the compile-time FB_BASE), not the atag address —
		 * console text painted at the atag fb was invisible on
		 * screen. The value below is the report. */
	} else {
		con_str("FBATAG", "missing, keeping compile-time base");
	}
	if (fdt_chosen_u64(dtb, "atag,videolfb-vramSize", &v))
		con_hex2("VRAM", "size=", (uint32_t)v, 0, 0);
	if (fdt_chosen_u64(dtb, "atag,videolfb-fps", &v))
		con_hex2("FPS", "x100=", (uint32_t)v, 0, 0);
	if (fdt_chosen_u64(dtb, "atag,videolfb-islcm_inited", &v))
		con_hex2("LCM", "inited=", (uint32_t)v, 0, 0);
	if (fdt_chosen_u64(dtb, "atag,videolfb-islcmfound", &v))
		con_hex2("LCM", "found=", (uint32_t)v, 0, 0);
	if (fdt_chosen_str(dtb, "atag,videolfb-lcmname", buf, sizeof buf))
		con_str("LCMNAME", buf);
	if (fdt_chosen_str(dtb, "bootargs", buf, sizeof buf))
		con_str("ARGS", buf);
}

/* Read-only peek at the Mali IP block. LK almost certainly leaves MFG
 * powered down, and a read into a gated domain can hang the bus: run this
 * LAST, only after everything else printed — a frozen screen with
 * "MALI reading" as the last line is itself the answer. */
static void mali_probe(void)
{
	con_str("MALI", "reading 0x13040000 (last step)");
	con_hex2("MALI", "00=", rd32(MALI_BASE + 0x00), "04=", rd32(MALI_BASE + 0x04));
	con_hex2("MALI", "08=", rd32(MALI_BASE + 0x08), "30=", rd32(MALI_BASE + 0x30));
}

/* Liveness proof: a flag block blinks and TICK lines (screen + serial)
 * keep counting, so "screen frozen at X" vs "alive" is never ambiguous.
 * The verdict is whether the marker WRITES verified (ufs_mark_ok), not
 * merely whether the GPT walk found expdb — attempt #3 showed the walk
 * can succeed while nothing lands on disk (sector-0 was clobbered by the
 * next LK boot's AEE table):
 *   - writes verified -> kick every second: the run NEVER falls back
 *     (screen stays dark forever until a manual power key);
 *   - writes dead     -> a deliberate PSCI reset after the F-coded delay:
 *     the phone loops on the logo and never reaches Android — the cycle
 *     length IS the "which stage failed" answer (table below).
 * Attempt #5 slept between kicks with WFI on the vtimer (thermal guess)
 * and its cycles still measured #4's ~19-20 s — meaning the run stalled
 * before the first kick of the delay loop: the timer IRQ never woke us.
 * No more interrupts: kick, busy-wait on cntpct, repeat. The verdict
 * arrives inside the first minute, so the ~18-min thermal budget that
 * motivated the WFI no longer applies. */
static uint64_t ldr_latch;	/* v45: loader return code once known */
static void heartbeat(void)
{
	for (uint32_t n = 0;; n++) {
		wdt_kick();
		spm_wdt_rearm();
		delay_ms(1000);
		/* live readouts: big PCM_WDT band + seconds counter, every second */
		con_line(40, "WDT", "val=", *(volatile uint32_t *)0x10006024UL,
			 "out=", *(volatile uint32_t *)0x1000612cUL);
		con_line(41, "TOP", "rgu=", *(volatile uint32_t *)0x10007000UL,
			 "nr2=", *(volatile uint32_t *)0x10007020UL);
		con_line(42, "SEC", "cnt=", n, "fc=", ufs_failcode());
		if (ldr_latch) {
			/* the code IS the verdict: keep it in the big band */
			con_big_hex((uint32_t)ldr_latch, 2, RED, BLACK);
		} else {
			con_big_hex(*(volatile uint32_t *)0x10006024UL, 8, GREEN, BLACK);
		}
		uint32_t c = (n & 1) ? RED : GREEN;
		for (int y = 0; y < 32; y++) {
			volatile uint32_t *l = con_fb + (con_h - 40 + y) * (con_stride / 4) + 40;
			for (int x = 0; x < 32; x++)
				l[x] = c;
		}
		if (n < 40)
			con_hex2("TICK", "n=", n, "irq=", irq_count);
		if (n % 60 == 0)
			ufs_mark(90 + (n / 60 > 8 ? 8 : n / 60), irq_count, n, 0);
		if (!ufs_mark_ok()) {
			/*
			 * Decode table (user times logo-to-logo; LK boots the
			 * logo ~6 s each cycle, so cycle ≈ delay + ~8 s):
			 *   cycle ~28 s -> F1 host/list never came up
			 *   cycle ~36 s -> F2 every read encoding rejected
			 *   cycle ~44 s -> F3 GPT header garbage
			 *   cycle ~52 s -> F4 entries/expdb unreadable
			 *   cycle ~60 s -> F5 walk fine, no write landed
			 *   ~19-20 s    -> the SPM/PCM SMC re-arm had no effect
			 *                  against the bite (attempt #7's
			 *                  question; next suspect: SSPM WDT
			 *                  whose reset path ignores the AP)
			 *   dark forever + no markers on disk -> mali probe
			 *                  hung the bus (fail-fast skipped it
			 *                  only when a fail code was set)
			 *   dark forever + heartbeat marks on disk -> the
			 *                  clean success path (writes land).
			 * Each second of the delay kicks, so LK's WDT cannot
			 * truncate the encoding when the kick register is live.
			 */
			uint32_t fail = ufs_failcode();
			if (fail < 1 || fail > 5)
				fail = 5;
			for (uint32_t s = 0; s < 20 + (fail - 1) * 8; s++) {
				wdt_kick();
				spm_wdt_rearm();
				delay_ms(1000);
			}
			smc(PSCI_SYSTEM_RESET, 0, 0, 0);
		}
	}
}

#ifdef SHIM_MIN
/* Attempt #14: minimal liveness probe — is LK jumping to our entry AT ALL?
 * Paints (blue screen + colorbars, red stripe at the rebound fb, green one
 * at the compile-time fb), blinks for exactly 10 seconds, PSCI-resets.
 * No UFS, no FDT dump, no drivers, nothing risky between entry and the
 * paint; the cycle rhythm itself is the answer: ~15 s cycles (LK splash +
 * 10 s) = we run; unchanged ~7 s = we never get jumped to and every bench
 * cycle this week was LK's own boot-fail loop, not shim or bite. */
static void shim_min_main(uint64_t dtb)
{
	(void)dtb;
	/* v16: the fresh pllog shows LK's display engine scans the logo fb at
	 * 0x7bd20000 ("lk logo: mt_disp_config_fb_layer, addr = 0x7bd20000",
	 * pitch 4352 = 1088*4), while this console painted the atag/videolfb
	 * address 0x7e605000 and the decompressed logo lands at 0x7a320000.
	 * Paint all three candidates distinctively — whichever the panel
	 * really scans changes color the moment we get control: blue first,
	 * then green, then yellow. Entry order matters: kick+disarm TOPRGU
	 * before any paint so a ~7-10 s watchdog cannot bite mid-test.
	 * Then blink a corner marker on candidate 1 for 60 s (kicking WDT
	 * every second) and PSCI-reset.
	 *   - colors + stays alive: shim runs, watchdog controlled. M1 wins.
	 *   - colors + still ~7 s loops: shim runs, some other bite.
	 *   - no colors, rhythm unchanged: payload never gets control. */

	wdt_kick();
	/* disarm TOPRGU: mode key 0x22000000 with EN=0 (ground truth #7) */
	*(volatile uint32_t *)0x10007000UL = 0x22000000UL;
	spm_wdt_rearm();

	for (int cand = 1; cand <= 3; cand++) {
		volatile uint32_t *o = (volatile uint32_t *)FB_BASE;
		uint32_t col = YELLOW;
		if (cand == 1)
			o = (volatile uint32_t *)0x7bd20000UL, col = BLUE;
		if (cand == 2)
			o = (volatile uint32_t *)0x7a320000UL, col = GREEN;
		for (int y = 0; y < 2400; y++)
			for (int x = 0; x < 1080; x++)
				o[y * 1088 + x] = col;
		delay_ms(1200);
	}

	for (uint32_t n = 0; n < 60; n++) {
		volatile uint32_t *l = (volatile uint32_t *)(0x7bd20000UL +
					    8 * 4352);
		for (int y = 0; y < 64; y++)
			for (int x = 0; x < 128; x++)
				l[x] = (n & 1) ? RED : BLUE;
		wdt_kick();
		delay_ms(1000);
	}
	smc(PSCI_SYSTEM_RESET, 0, 0, 0);
}
#endif

/*
 * Attempt #11 entry probe: with MMU off and nothing initialized, write one
 * SV9 record to three offsets of LK's persistent ram zone (zone start, +0x100
 * and the v10 slot-0 band). If this row survives into `oem lkmsg` while
 * pdm_row does not, something between entry and the probe run died; if even
 * this row is absent, the write path itself is blocked (TZ carveout).
 */
static void pdm_entry_probe(void){
	char buf[64];
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t));
	for (int i = 0; i < 64; i++)
		buf[i] = '0' + (i & 7);
	buf[0] = 'S'; buf[1] = 'V'; buf[2] = '9';
	pdm_hexn(buf + 3, 0, 2);		/* cycle 0 */
	pdm_hexn(buf + 5, 0xf0, 2);	/* stage: entry probe */
	pdm_hexn(buf + 7, 0xf0, 2);	/* fail: entry probe */
	pdm_hexn(buf + 9, t, 8);
	pdm_hexn(buf + 17, *(volatile uint32_t *)0x10006024UL, 8);
	pdm_hexn(buf + 25, *(volatile uint32_t *)0x1000612cUL, 8);
	pdm_hexn(buf + 33, *(volatile uint32_t *)0x10007000UL, 8);
	pdm_hexn(buf + 41, *(volatile uint32_t *)0x10007020UL, 8);
	pdm_hexn(buf + 49, 0xf00dUL, 8);
	pdm_hexn(buf + 57, 0, 6);
	buf[63] = '!';
	for (int k = 0; k < 3; k++) {
		uint64_t *dst = (uint64_t *)(PDM_ZONE + 0x100UL * k * 256 +
					     (k ? 0UL : 0UL));
		uint64_t p = PDM_ZONE;
		/* k=0 -> zone start, k=1 -> +0x100, k=2 -> +0x1a000 */
		if (k == 2)
			dst = (uint64_t *)PDM_SLOT0;
		else
			dst = (uint64_t *)(p + 0x100UL * k);
		for (int i = 0; i < 8; i++)
			dst[i] = *(uint64_t *)(buf + i * 8);
		cache_cleaninv((void *)dst, 64);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

void shim_main(uint64_t dtb)
{
	pdm_entry_probe();

#ifdef SHIM_MIN
	shim_min_main(dtb);	/* never returns */
#endif

	/* Attempt #7: the SPM/PCM secure watchdog is the prime suspect for the
	 * ~10-12 s bite (#4-#6 all measured identical ~19-20 s cycles regardless
	 * of kick schedule). Re-arm it through the kernel's own SMC before
	 * anything else; kick the TOPRGU too — while it is off this is a no-op,
	 * and if some path re-arms it later it is another layer of cover. */
	spm_wdt_rearm();
	wdt_kick();
	uart_init();	/* serial first: it survives even a dead panel */
	uart_puts("\n[shim] rosemary M1\n");

	stage = "early";
	con_clear(BLACK);
	con_colorbars();
	con_str("SHIM", "rosemary diagnostics v45 (ldr-sticky)");
	pdm_cycle_begin();
	dump_fdt(dtb);
	pdm_row(0, 0, rsr("mpidr_el1"));
	/* Screen readout (attempt #12): the eyes are the UART. */
	con_line(40, "WDT", "val=", *(volatile uint32_t *)0x10006024UL,
		 "out=", *(volatile uint32_t *)0x1000612cUL);
	con_line(41, "TOP", "rgu=", *(volatile uint32_t *)0x10007000UL,
		 "nr2=", *(volatile uint32_t *)0x10007020UL);
	con_line(42, "SEC", "cnt=", 0, "fc=", 0);
	con_big_hex(*(volatile uint32_t *)0x10006024UL, 8, GREEN, BLACK);
	/* Inspect/trace (v20): the counters painted the flow cursor down into
	 * the big-hex/blinker band; every line below OVERWROTE it. Continue
	 * the text flow in the blank middle band so the UFS dump and the
	 * partition walk are visible over the counters. */
	con_set_row(14);
	ufs_mark(10, dtb, rsr("cntfrq_el0"), irq_count);
	/* stage 10 (FDT read): a no-op until the GPT walk below opens the
	 * channel — the first record that can ever stick is stage 20. */
	wdt_kick();
	con_skip();

	/* Storage second: it owns the marker channel every later stage
	 * writes, so the GPT walk happens before anything can die. */
	stage = "ufs";
	test_ufs();	/* writes stage 20 itself when misc is found */
	wdt_kick();
	pdm_row(1, ufs_failcode(), ufs_host_hcs());
	/* WDT clock-rate pair: two records 3 s apart, no matter what the
	 * walk verdict was. If PCM_WDT_VAL (record f[13] low 32) advances
	 * ~32768 tick/s between them, the secure PCM watchdog is armed and
	 * counting — the biter named. If it is frozen, the biter is not. */
	ufs_mark(22, 0, 0, 0);
	pdm_row(2, 0, 0);		/* row 2: t0 of the rate pair */
	delay_ms(3000);
	ufs_mark(23, 0, 0, 0);
	wdt_kick();
	if (ufs_failcode()) {
		/* Nothing downstream can report anything: go straight to the
		 * verdict instead of risking a bus hang (mali) before the
		 * coded reset runs. heartbeat() does not return. */
		con_str("SHIM", "fail-fast");
		pdm_row(3, ufs_failcode(), 1);
		heartbeat();
	}
	pdm_row(3, ufs_failcode(), 2);
	con_skip();

	stage = "loader";
	{
		const char *why = loader_boot(dtb);
		/* v44: the return string disambiguates "loader bailed early"
		 * from "the kernel genuinely returned": every exit gets its
		 * own record: 0x1A = xnu returned, 0x26+code = a bail. */
		static const struct { const char *s; uint64_t code; } codes[] = {
		    { "no initrd in /chosen", 1 },
		    { "no SWEETXNU payload", 2 },
		    { "bad payload header", 3 },
		    { "ramdisk overlaps kernel memory", 4 },
		    { "PT readback: adrp x25 site mismatch", 5 },
		    { "xnu returned", 9 },
		};
		uint64_t code = 0;
		for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
			const char *p = codes[i].s, *q = why;
			while (*p && *p == *q) { p++; q++; }
			if (!*p && !*q)
				code = codes[i].code;
		}
		ufs_mark(0x25, code ? code : 0xFF, 0, 0);
		ufs_sticky(0x25);	/* v45: the return code must survive the
					 * heartbeat's every-60-s re-marks */
		ldr_latch = code ? code : 0xFF;
		con_str("LOADER", why);
		con_line(10, "LDRRC", "code=", (uint32_t)code, "why=", 0);
	}
	ufs_mark(30, irq_count, 0, 0);
	wdt_kick();
	con_skip();

	stage = "psci";
	uint64_t pv = smc(PSCI_VERSION, 0, 0, 0);
	con_hex2("PSCI", "ver=", (uint32_t)pv,
		 "smccc=", (uint32_t)smc(SMCCC_VERSION, 0, 0, 0));
	ufs_mark(40, pv, irq_count, 0);
	wdt_kick();
	con_skip();

	stage = "smp";
	test_smp();
	{
		uint64_t m = 0;
		for (int i = 0; i < NR_CPUS; i++)
			if (sec_mpidr[i])
				m |= 1ULL << i;
		ufs_mark(50, m, 0, 0);	/* cores that really ran secondary_main */
	}
	wdt_kick();
	con_skip();

	stage = "gic";
	test_gic();
	ufs_mark(60, irq_count, irq_other, irq_last);
	wdt_kick();
	con_skip();

	stage = "mali";
	ufs_mark(70, 0, 0, 0);	/* 70 = about to peek; a bus hang leaves 70 */
	mali_probe();
	ufs_mark(71, 0, 0, 0);	/* 71 = the peek returned */
	con_skip();

	stage = "done";
	ufs_mark(99, irq_count, 0, 0);
	con_str("DONE", "M1 complete; heartbeat below");
	heartbeat();
}

#endif /* BOARD_ROSEMARY */
