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

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	con_hex("JUMP", entry_pa);
	con_str("XNU", "jumping (fbcon clears screen)");

	ufs_mark(0x19, entry_pa, (uint32_t)con_fb, 0);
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

	/* v35 kernel-page probes: the ONLY thing never tested is execution
	 * from the kernel's own region (v33/v34 executed at the stub page;
	 * v34 also proved the beacon's words incl. all 16 fb stores run fine
	 * there). blr_probe() pastes the 2-insn stub at a kernel page and blrs
	 * it; the returned x9 (0x42) is recorded so a surviving mark names a
	 * page where fetch+return works. A wedge/die shows as the next mark
	 * never landing (plus the 0x1B trap record when it faults visibly).
	 * The kernel is re-copied from the payload every boot, so these
	 * scribbles are diagnostic-only and healed on the next boot. */
	static const uint32_t probe_stub[2] = { 0xD2800849, 0xD61F03C0 };
	uint64_t p1 = 0, p2 = 0, p3 = 0;
	volatile uint32_t *s1 = (volatile uint32_t *)(entry_pa - 0x1000);
	volatile uint32_t *s2 = (volatile uint32_t *)(entry_pa + 0x1000);
	volatile uint32_t *s3 = (volatile uint32_t *)(entry_pa + 0x8000);
	s1[0] = probe_stub[0]; s1[1] = probe_stub[1];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb");
	__asm__ volatile(
	    "adr x30, 1f\n"
	    "blr %1\n"
	    "1: str x9, %0\n"
	    : "=m"(p1) : "r"(entry_pa - 0x1000) : "x9", "x30", "memory");
	ufs_mark(0x20, entry_pa - 0x1000, p1, 0);
	s2[0] = probe_stub[0]; s2[1] = probe_stub[1];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb");
	__asm__ volatile(
	    "adr x30, 1f\n"
	    "blr %1\n"
	    "1: str x9, %0\n"
	    : "=m"(p2) : "r"(entry_pa + 0x1000) : "x9", "x30", "memory");
	ufs_mark(0x21, entry_pa + 0x1000, p2, 0);
	s3[0] = probe_stub[0]; s3[1] = probe_stub[1];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb");
	__asm__ volatile(
	    "adr x30, 1f\n"
	    "blr %1\n"
	    "1: str x9, %0\n"
	    : "=m"(p3) : "r"(entry_pa + 0x8000) : "x9", "x30", "memory");
	ufs_mark(0x22, entry_pa + 0x8000, p3, 0);

	((xnu_entry_t)entry_pa)(ba_pa);
	ufs_mark(0x1a, 0, 0, 0);
	return "xnu returned";
}
