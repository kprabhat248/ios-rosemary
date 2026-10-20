/*
 * Cache maintenance (attempt #10). The shim boots with LK's caches left in
 * whatever state the bootloader had: with MMU off but D-cache live, plain
 * stores sit in dirty lines and DMA (UFS) reads stale bytes — which answers
 * why the UFS write probe never landed and why readback "verified" writes
 * the device never saw. Every DMA buffer and every out-of-cycles record is
 * clean+invalidated by virtual address before it may go out or come in.
 */
#include <stdint.h>

static inline uint64_t ctr_el0(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(v));
	return v;
}

/* Clean+invalidate [p, p+n) by virtual address, one line at a time; the
 * CTR_EL0 DminLine field gives the line size words (see JESD ARM CTR). */
void cache_cleaninv(void *p, unsigned n)
{
	uint64_t c = ctr_el0();
	uint64_t line = 4u << ((c >> 16) & 0xf);	/* DminLine: words */
	uintptr_t va = (uintptr_t)p & ~(line - 1);
	uintptr_t end = (uintptr_t)p + n;

	while (va < end) {
		__asm__ volatile("dc civac, %0" :: "r"(va) : "memory");
		va += line;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Clean only (for before-DMA on shared dirty buffers we do not want
 * re-fetched from DRAM mid-flight). */
void cache_clean(void *p, unsigned n)
{
	uint64_t c = ctr_el0();
	uint64_t line = 4u << ((c >> 16) & 0xf);
	uintptr_t va = (uintptr_t)p & ~(line - 1);
	uintptr_t end = (uintptr_t)p + n;

	while (va < end) {
		__asm__ volatile("dc cvac, %0" :: "r"(va) : "memory");
		va += line;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}
