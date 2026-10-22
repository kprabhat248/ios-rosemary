/*
 * Milestone 4: act as iBoot for xnu.
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: find the payload in the ABL ramdisk, copy the
 * segments to phys_base + (vmaddr - virt_base), place the ADT and
 * boot_args behind the kernel, and jump to the entry point with the MMU
 * and caches off, x0 = boot_args (physical).
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"
#include "ufs.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

/* MMU off: everything is Device memory, so copy in aligned 8-byte words. */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++)
		d[i] = 0;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

const char *loader_boot(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;

	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return "no initrd in /chosen";
	con_hex2("INITRD", "lo=", rd_start, "hi=", rd_end);

	const struct payload *p = (const struct payload *)rd_start;
	if (!magic_ok(p->magic))
		return "no SWEETXNU payload";
	if (p->version != 1 || (p->adt_off & 7) || (rd_start & 7))
		return "bad payload header";

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	con_hex2("PHYS", "base=", p->phys_base, "size=", p->mem_size);
	con_hex("VIRT", p->virt_base);
	con_hex("ENTRY", p->entry_va);

	/* The payload must not overlap where the kernel goes. */
	if (rd_end > p->phys_base && rd_start < p->phys_base + p->mem_size)
		return "ramdisk overlaps kernel memory";

	/* v43 PT readback: the kernel's _start builds its early page tables at
	 * x25 = adrp (PC-relative, MMU off) — at runtime a PA fixed by this
	 * build. If the PREVIOUS cycle's kernel reached those stores before its
	 * silent hang and warm-DRAM survives the WDT reset, this cycle reads
	 * exactly those bytes here — BEFORE our copy64 overwrites the region.
	 * bootzone_pa = ((sfc_pa+0x68)&~0xFFF) + (imm21 from the adrp word)<<12,
	 * with the adrp word read back from the payload and asserted. */
	uintptr_t sfc_va_ = p->entry_va + 0x1C64;
	/* v46: the site's segment is the one that CONTAINS it, not segs[0] —
	 * using segs[0] produced a bogus file offset on device (v45 verdict:
	 * code 5) while the same math against the containing segment matched
	 * the file on the host. */
	const struct payload_seg *s0 = p->segs;
	for (uint32_t i = 0; i < p->nsegs; i++)
		if (p->segs[i].vmaddr <= sfc_va_ + 0x68 &&
		    sfc_va_ + 0x68 < p->segs[i].vmaddr + p->segs[i].vmsize)
			s0 = &p->segs[i];
	uint64_t ploff = s0->file_off + (sfc_va_ + 0x68 - s0->vmaddr);
	uint64_t plo_hi = (uint64_t)ploff >> 32;
	uint32_t adrp_w = 0;
	{
		volatile const uint32_t *pw = (volatile const uint32_t *)(rd_start + ploff);
		adrp_w = pw[0];
		if (adrp_w != 0xF0FFE779u)
			return "PT readback: adrp x25 site mismatch";
	}
	uint32_t immlo = (adrp_w >> 29) & 3;
	uint32_t immhi = (adrp_w >> 5) & 0x7FFFF;
	uint32_t imm21u = (immhi << 2) | immlo;
	/* treat imm21 as signed */
	uint64_t imm21s = imm21u;
	if (imm21u & (1u << 20))
		imm21s -= (1ull << 21);
	uintptr_t bootzone_pa = ((sfc_va_ + 0x68 + pa_of_va_base) & ~(uintptr_t)0xFFF)
				+ ((uintptr_t)imm21s << 12);
	uint64_t ck = 0;
	for (uint64_t i = 0; i < 32 * 1024; i += 8)
		ck += *(volatile const uint64_t *)(bootzone_pa + i);
	con_line(3, "PTLOC", "off=", (uint32_t)ploff, "hi=", (uint32_t)(ploff >> 32));
	con_line(4, "PTBA ", "lo=", (uint32_t)bootzone_pa,
		 "hi=", (uint32_t)(bootzone_pa >> 32));
	con_line(5, "PTCKL", "sum=", (uint32_t)ck, 0, 0);
	con_line(6, "PTCKH", "sum=", (uint32_t)(ck >> 32), 0, 0);
	ufs_mark(0x30, bootzone_pa, (uint32_t)ck, (uint32_t)(ck >> 32));
	ufs_sticky(0x25);	/* v47/v55: allow pre-jump stage 0x25 to record post-wdt-disarm state */
	/* v53: NZ0 (deepest) was erased ~1s post-print in v52 (row 12).
	 * Print order reversed: deepest word LAST at row 17. */
	static const char hx[] = "0123456789ABCDEF";
	volatile const uint64_t *zh =
		(volatile const uint64_t *)(bootzone_pa + 0x8000);
	int nz = 0;
	for (int32_t o = 4095; o >= 0 && nz < 6; o--) {
		if (!zh[o])
			continue;
		char tag[10];
		uint32_t bytes = 0x8000 + o * 8;
		tag[0] = 'N'; tag[1] = 'Z'; tag[2] = (char)('0' + nz);
		tag[3] = ' '; tag[4] = 'z';
		tag[5] = hx[(bytes >> 12) & 0xF]; tag[6] = hx[(bytes >> 8) & 0xF];
		tag[7] = hx[(bytes >> 4) & 0xF]; tag[8] = hx[bytes & 0xF];
		tag[9] = 0;
		con_line(17 - nz, tag, "lo=", (uint32_t)zh[o],
			 "hi=", (uint32_t)(zh[o] >> 32));
		nz++;
	}
	if (!nz)
		con_line(12, "L3NIL", "sum=", 0u, 0u, 0u);

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		copy64(dst, rd_start + s->file_off, s->file_size);
		if (s->vmsize > s->file_size)
			zero64(dst + ((s->file_size + 7) & ~7UL), s->vmsize - ((s->file_size + 7) & ~7UL));
	}
	con_hex2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va_base);
	/* Everything below ENTRY prints past the console's last visible row, so
	 * the mark band is the only readable trail: 0x18 = segments copied,
	 * 0x19 = about to jump, 0x1A = the entry call returned. A cross-cycle
	 * photo of MPREV shows which stage the previous boot reached. */
	ufs_mark(0x18, rd_end, pa_of_va_base, p->nsegs);

	/* ADT, then boot_args, behind the kernel; everything below topOfKernelData is ours. */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, rd_start + p->adt_off, p->adt_size);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = (uint64_t)(uintptr_t)con_fb;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = con_stride;
	ba->Video.v_width = con_w;
	ba->Video.v_height = con_h;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;
	con_hex2("BOOTARG", "pa=", ba_pa, "top=", top);

	/* v40: dump the exact words the kernel's sfc ldr chain reads back.
	 * sfc does ldr x22,[x20+8] / x23,[x20+0x10] / x24,[x20+0x18] /
	 * x26,[x20+0x2D0] right after the paint — if any of these differs from
	 * QEMU's builder (virt_base=0xfffffe0006000000, phys_base, mem_size,
	 * bootFlags=0), the slide/zero math goes wrong and can hang the bus
	 * without an abort. Readback through the same volatile struct the
	 * jump hands over. */
	con_hex2("BA+x08", "virt=",
		 (uint32_t)(ba->virtBase >> 32), "+lo=", (uint32_t)ba->virtBase);
	con_hex2("BA+x10", "phys=",
		 (uint32_t)(ba->physBase >> 32), "+lo=", (uint32_t)ba->physBase);
	con_hex2("BA+x18", "mem=",
		 (uint32_t)(ba->memSize >> 32), "+lo=", (uint32_t)ba->memSize);
	con_hex2("BA+x28", "fb=",
		 (uint32_t)(uintptr_t)con_fb, "rowb=", con_stride);
	con_hex2("BA+2D0", "flags=",
		 (uint32_t)(ba->bootFlags >> 32), "+lo=", (uint32_t)ba->bootFlags);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	con_hex("JUMP", entry_pa);
	con_str("XNU", "jumping (fbcon clears screen)");

	ufs_mark(0x19, entry_pa, (uint32_t)con_fb, 0);
	/* v41: pin the four words the kernel's ldr chain reads onto rows 6-9
	 * (the LCM inited/found/name/ARGS filler rows — always on screen). The
	 * flowing prints put them past the last visible row, which wasted the
	 * v40 cycle. v42: save/restore the flowing row so nothing printed after
	 * the pins gets reflowed over them. */
	int row_saved = con_get_row();
	con_line(6, "BA+x08", "hi=", (uint32_t)(ba->virtBase >> 32),
		 "lo=", (uint32_t)ba->virtBase);
	con_line(7, "BA+x10", "hi=", (uint32_t)(ba->physBase >> 32),
		 "lo=", (uint32_t)ba->physBase);
	con_line(8, "BA+x18", "hi=", (uint32_t)(ba->memSize >> 32),
		 "lo=", (uint32_t)ba->memSize);
	con_line(9, "BA+2D0", "hi=", (uint32_t)(ba->bootFlags >> 32),
		 "lo=", (uint32_t)ba->bootFlags);
	con_set_row(row_saved);
	/* v31 probes, in the order they run:
	 *   dash "A" (right gutter, y=300) = we reached this point at all;
	 *   stage 0x1C = dsb sy + ic iallu completed;
	 *   stage 0x1D = the second dsb sy + isb completed;
	 *   dash "B" (right gutter, y=360) = about to blr into xnu;
	 *   the v30 kernel beacon (white dash, y=420) = xnu's first instructions ran.
	 * A silent freeze narrows by which of these is the newest surviving one. */
	con_dash(900, 300, 32, 6, WHITE);
	__asm__ volatile("dsb sy; ic iallu" ::: "memory");
	ufs_mark(0x1C, entry_pa, (uint32_t)con_fb, 0);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	ufs_mark(0x1D, entry_pa, ba_pa, 0);
	con_dash(900, 360, 32, 6, WHITE);

	/* v32 fetch-probe: read the kernel's first word as data. If stage 0x1E
	 * survives with a plausible word, entry_pa was readable to the very
	 * jump and the silent wedge is specific to the instruction fetch. A
	 * freeze before 0x1E means even a data read of the first word died
	 * after the ic iallu — a different, much wider story. */
	uint32_t first_word;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(first_word) : "r"(entry_pa));
	ufs_mark(0x1E, entry_pa, first_word, 0);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	/* v33 fetch-stub: prove the region itself is executable. A 2-insn stub
	 * (movz x9,#0x42; br x30) lands in a free page above boot_args — same
	 * 4 GiB window, different page from the kernel text — and blrs to it
	 * with x30 pinned to a continuation that records stage 0x1F with x9.
	 * 0x1F with x9=0x42 = fetch+return works here, so the kernel's own
	 * page (entry_pa) is the specific problem. Silence again = every
	 * fetch from the >=4 GiB window dies (EMI-MPU/fabric story). */
	uintptr_t stub_pa = top + PAGE_16K;
	volatile uint32_t *stub = (volatile uint32_t *)stub_pa;
	stub[0] = 0xD2800849;	/* movz x9, #0x42 */
	stub[1] = 0xD61F03C0;	/* br x30 — return to the shim */
	uint64_t x9_after = 0;
	__asm__ volatile(
	    "dsb sy; ic iallu; dsb sy; isb\n"
	    "adr x30, 1f\n"
	    "blr %1\n"
	    "1: str x9, %0\n"
	    : "=m"(x9_after)
	    : "r"(stub_pa)
	    : "x9", "x30", "memory");
	ufs_mark(0x1F, stub_pa, x9_after, first_word);

	/* v36: the two untested exact targets.
	 * v35 proved fetch+return works at kernel-region pages -0x1000,
	 * +0x1000, +0x8000 — but never AT entry_pa itself, and never at the
	 * beacon's B target _start_first_cpu (entry+0x1C64), which is where
	 * the real path goes. So: paste the stub AT entry_pa (0x23), paste it
	 * AT _start_first_cpu (0x24), restore the exact original words for
	 * both sites, then the real blr as always last. */
	uint32_t entry_words[20];
	for (int i = 0; i < 20; i++)
		entry_words[i] = ((volatile uint32_t *)entry_pa)[i];
	uintptr_t sfc_pa = entry_pa + 0x1C64;	/* the beacon's B target */
	uint32_t sfc_words[2] = {
	    ((volatile uint32_t *)sfc_pa)[0],
	    ((volatile uint32_t *)sfc_pa)[1] };

	volatile uint32_t *e = (volatile uint32_t *)entry_pa;
	e[0] = 0xD2800849;	/* movz x9, #0x42 */
	e[1] = 0xD61F03C0;	/* br x30 */
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb");
	uint64_t e9 = 0;
	__asm__ volatile(
	    "adr x30, 1f\n"
	    "blr %1\n"
	    "1: str x9, %0\n"
	    : "=m"(e9) : "r"(entry_pa) : "x9", "x30", "memory");
	ufs_mark(0x23, entry_pa, e9, 0);

	volatile uint32_t *s = (volatile uint32_t *)sfc_pa;
	s[0] = 0xD2800849; s[1] = 0xD61F03C0;
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb");
	uint64_t s9 = 0;
	__asm__ volatile(
	    "adr x30, 1f\n"
	    "blr %1\n"
	    "1: str x9, %0\n"
	    : "=m"(s9) : "r"(sfc_pa) : "x9", "x30", "memory");
	ufs_mark(0x24, sfc_pa, s9, 0);

	/* restore the kernel's exact bytes at both sites, then the real jump */
	for (int i = 0; i < 20; i++)
		e[i] = entry_words[i];
	s[0] = sfc_words[0]; s[1] = sfc_words[1];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb");

#ifdef BOARD_ROSEMARY
	/* 1. Kick and disarm MTK TOPRGU AP hardware watchdog @0x10007000:
	 *    RESTART = 0x1971 (kick key)
	 *    MODE = (current_mode & ~1) | 0x22000000 (key 0x22000000, EN=0)
	 *    Also write with bit 4 set: (current_mode & ~1) | 0x22000010 */
	*(volatile uint32_t *)0x10007008UL = 0x1971;
	uint32_t m = *(volatile uint32_t *)0x10007000UL;
	*(volatile uint32_t *)0x10007000UL = (m & ~1U) | 0x22000000UL;
	*(volatile uint32_t *)0x10007000UL = (m & ~1U) | 0x22000010UL;
	*(volatile uint32_t *)0x10007008UL = 0x1971;

	/* 2. Disarm MTK security_ao hardware watchdog @0x1001a000 (armed by LK):
	 *    Unlock key 0xad98 -> 0x1001a100, clear WDT_VAL at 0x1001a080,
	 *    clear enable bit at 0x1001a108, re-lock 0 -> 0x1001a100 */
	*(volatile uint32_t *)0x1001a100UL = 0xad98UL;
	*(volatile uint32_t *)0x1001a080UL = 0;
	*(volatile uint32_t *)0x1001a108UL = 0;
	*(volatile uint32_t *)0x1001a100UL = 0;

	/* 3. Disarm MTK SPM PCM watchdog @0x10006000 directly in hardware:
	 *    - Unlock SPM register writes with SPM_REGWR_CFG_KEY (0x0b160001) to 0x10006000
	 *    - Clear PCM_WDT_EN (bit 8) and PCM_WDT_WAKE_MODE (bit 9) in PCM_CON1 (0x1000601c)
	 *    - Clear PCM_WDT_VAL (0x10006024) */
	*(volatile uint32_t *)0x10006000UL = 0x0b160001UL;
	uint32_t con1 = *(volatile uint32_t *)0x1000601cUL;
	*(volatile uint32_t *)0x1000601cUL = 0x0b160000UL | (con1 & ~(3U << 8));
	*(volatile uint32_t *)0x10006024UL = 0;

	/* 4. Disarm / extend MediaTek SPM/PCM watchdog via ATF SMC:
	 *    First set a large timeout (86400 seconds = 24h) in case watchdog cannot be disabled,
	 *    then call with enable=0 to disable it. */
	{
		register uint64_t w_x0 __asm__("x0") = 0xC200022AUL;
		register uint64_t w_x1 __asm__("x1") = 8;
		register uint64_t w_x2 __asm__("x2") = 1;
		register uint64_t w_x3 __asm__("x3") = 86400UL;
		__asm__ volatile("smc #0"
				 : "+r"(w_x0), "+r"(w_x1), "+r"(w_x2), "+r"(w_x3)
				 :
				 : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
				   "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	}
	{
		register uint64_t w_x0 __asm__("x0") = 0xC200022AUL;
		register uint64_t w_x1 __asm__("x1") = 8;
		register uint64_t w_x2 __asm__("x2") = 0;
		register uint64_t w_x3 __asm__("x3") = 0;
		__asm__ volatile("smc #0"
				 : "+r"(w_x0), "+r"(w_x1), "+r"(w_x2), "+r"(w_x3)
				 :
				 : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
				   "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	}
	__asm__ volatile("dsb sy; isb" ::: "memory");
	ufs_mark(0x25, *(volatile uint32_t *)0x10006024UL, *(volatile uint32_t *)0x1000612cUL, *(volatile uint32_t *)0x1000601cUL);
#endif

	((xnu_entry_t)entry_pa)(ba_pa);
	ufs_mark(0x1a, 0, 0, 0);
	return "xnu returned";
}
