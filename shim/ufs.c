/*
 * Milestone 5 probe: can we talk to the internal UFS that ABL booted from?
 *
 * Runs with the MMU off (all memory Device, so DMA is coherent with no cache
 * maintenance). Dumps the UFSHCI registers ABL left behind and, if the host
 * is enabled and the link is up, points the transfer request list at our own
 * buffers and issues READ-ONLY SCSI commands on LUN 0.
 *
 * Rosemary only: `ufs_mark()` writes one 4 KiB record into `expdb` (the
 * throwaway AEE crash-log partition) — the marker channel that carries M1
 * results back when the panel never paints. Sweet stays strictly read-only
 * (all of it sits under #ifdef BOARD_ROSEMARY; the WRITE(10) branch in
 * scsi() is dead code there because sweet never issues opcode 0x2a).
 *
 * Register layout and descriptor formats: JEDEC UFSHCI (JESD223).
 */
#include <stdint.h>
#include "console.h"	/* pulls board.h: UFS_BASE */
#include "ufs.h"
#include "cache.h"

#define REG_CAP		0x00
#define REG_VER		0x08
#define REG_IS		0x20
#define REG_HCS		0x30
#define REG_HCE		0x34
#define REG_UTRLBA	0x50
#define REG_UTRLBAU	0x54
#define REG_UTRLDBR	0x58
#define REG_UTRLCLR	0x5c
#define REG_UTRLRSR	0x60

#define HCS_DP		(1u << 0)
#define HCS_UTRLRDY	(1u << 1)
#define HCS_UCRDY	(1u << 3)

#define BLOCK		4096u

static inline uint32_t ufs_rd(uint32_t off) { return *(volatile uint32_t *)(UFS_BASE + off); }
static inline void ufs_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(UFS_BASE + off) = v; }

/* UTP transfer request descriptor (32 bytes). */
struct utrd {
	uint32_t dw0;		/* [31:28] CT, [26:25] DD, [24] I */
	uint32_t dw1;
	uint32_t dw2;		/* [7:0] OCS */
	uint32_t dw3;
	uint32_t ucdba;		/* command descriptor base, 128-byte aligned */
	uint32_t ucdbau;
	uint32_t resp;		/* [31:16] response UPIU offset, [15:0] length (DWORDs) */
	uint32_t prdt;		/* [31:16] PRDT offset, [15:0] entries (DWORDs/entries) */
};

/* UTP command descriptor: command UPIU, response UPIU, PRDT. */
struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;	/* dbc = byte count - 1 */
	} prdt[1];
};

static struct utrd utrl[32] __attribute__((aligned(1024)));
static struct ucd ucd __attribute__((aligned(128)));
static uint8_t data[2 * BLOCK] __attribute__((aligned(4096)));

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t));
	return t;
}

/* Timer frequency differs per board (19.2 MHz sweet, 13 MHz MT6785): always
 * ask CNTFRQ_EL0 instead of hardcoding. */
static uint64_t cntfrq(void)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f;
}

static void zero(void *p, unsigned n)
{
	volatile uint8_t *b = p;
	for (unsigned i = 0; i < n; i++)
		b[i] = 0;
}

/* Bootimg magic scan: look for "ANDROID!" == LE words 0x52444E41 0x2144494F. */
static uint32_t ufs_scan(uintptr_t base, uint32_t span) __attribute__((unused));
static uint32_t ufs_scan(uintptr_t base, uint32_t span)
{
	for (uintptr_t p = base; p + 16 <= base + span; p += 4) {
		volatile uint32_t *w = (volatile uint32_t *)p;
		if (w[0] == 0x52444E41 && w[1] == 0x2144494F)
			return (uint32_t)p;
	}
	return 0;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* gcc inlines __builtin_strcmp; clang lowers it to a libc call we don't
 * have (-nostdlib) — write it out. */
static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int scsi_ct1 = 1;	/* UTRD CT encoding: 1 = UFS-storage, 0 = SCSI */
static int scsi_int = 1;	/* UTRD I bit (interrupt on completion) */
static uint8_t scsi_lun;	/* logical unit: rosemary maps boot/preloader LU at 0 */
static uint32_t scsi_to_ms = 500;	/* doorbell wait; probe uses short waits */
static uint32_t last_hcs;
static int fail_code;		/* 0 = ok; 1..5 = where the run died (heartbeat
				 * encodes this as a black-screen length) */

uint32_t ufs_host_hcs(void) { return last_hcs; }

/* Re-point the host at our list and clear every doorbell: called before a
 * command when the previous one wedged (a mis-sized write leaves the device
 * waiting for a data phase that never comes, and the next command hangs). */
static void ufs_list_reset(void)
{
	ufs_wr(REG_UTRLRSR, 0);
	ufs_wr(REG_UTRLCLR, 0xffffffffu);
	ufs_wr(REG_UTRLBA, (uint32_t)(uintptr_t)utrl);
	ufs_wr(REG_UTRLBAU, (uint32_t)((uintptr_t)utrl >> 32));
	ufs_wr(REG_UTRLRSR, 1);
}

/*
 * Issue one SCSI command (read, write or no data) in slot 0.
 * Returns 0 on success, otherwise a code describing the failure stage.
 */
static uint32_t scsi(uint8_t lun, const uint8_t *cdb, unsigned cdb_len, void *buf, uint32_t len,
    uint32_t *ocs_out, uint32_t *status_out)
{
	static uint8_t tag;
	static int stale;
	if (stale) {
		ufs_list_reset();
		stale = 0;
	}
	zero(&utrl[0], sizeof(utrl[0]));
	zero(&ucd, sizeof(ucd));

	/* WRITE(10) (0x2a) transfers host->device; everything else here is
	 * either no-data or a read (device->host, UPIU R / UTRD DD=2). */
	unsigned out = len && cdb[0] == 0x2a;

	/* Command UPIU: header (12 bytes), expected length, CDB. */
	ucd.cmd[0] = 0x01;			/* transaction type: COMMAND */
	ucd.cmd[1] = out ? 0x20 : (len ? 0x40 : 0x00);	/* flags: W or R */
	ucd.cmd[2] = scsi_lun;			/* LU (v22: selective — LUN 0 is the 4 MiB boot LU) */
	ucd.cmd[3] = ++tag;
	ucd.cmd[12] = len >> 24;
	ucd.cmd[13] = len >> 16;
	ucd.cmd[14] = len >> 8;
	ucd.cmd[15] = len;
	for (unsigned i = 0; i < cdb_len; i++)
		ucd.cmd[16 + i] = cdb[i];

	uintptr_t ucd_pa = (uintptr_t)&ucd;
	/* CT (bits 29:28): 1 = UFS-storage (required by UFS 2.0 per the MTK
	 * patch in ufshcd.c), 0 = plain SCSI. I (bit 24) requests an
	 * interrupt on completion — the read probe varies both, because a
	 * wrong encoding gets rejected before any data moves. */
	utrl[0].dw0 = ((uint32_t)scsi_ct1 << 28) | ((out ? 1u : (len ? 2u : 0u)) << 25) |
	    (scsi_int ? (1u << 24) : 0u);
	utrl[0].dw2 = 0x0f;			/* OCS: invalid until the host updates it */
	utrl[0].ucdba = (uint32_t)ucd_pa;
	utrl[0].ucdbau = (uint32_t)(ucd_pa >> 32);
	utrl[0].resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uintptr_t buf_pa = (uintptr_t)buf;
		ucd.prdt[0].addr_lo = (uint32_t)buf_pa;
		ucd.prdt[0].addr_hi = (uint32_t)(buf_pa >> 32);
		ucd.prdt[0].dbc = len - 1;
		utrl[0].prdt = (1024u / 4) << 16 | 1;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	/* Push our writes out of the (live!) data cache so both the
	 * descriptor fetch and the DMA data see DRAM, and drop stale lines
	 * for the completion reads. */
	cache_clean(&utrl[0], sizeof(utrl[0]));
	cache_clean(&ucd, sizeof(ucd));
	if (len)
		cache_cleaninv(buf, len);
	__asm__ volatile("dsb sy" ::: "memory");

	ufs_wr(REG_UTRLDBR, 1);
	uint64_t start = ticks();
	uint64_t limit = start + cntfrq() * scsi_to_ms / 1000;
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (ticks() - start > limit) {
			ufs_wr(REG_UTRLCLR, ~1u);	/* clear slot 0 (write 0 to the bit) */
			stale = 1;
			return 1;			/* timeout */
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	/* Device wrote OCS/response (and read data on reads): drop our stale
	 * lines before the caller looks. */
	cache_cleaninv(&ucd, sizeof(ucd));
	cache_cleaninv(&utrl[0], sizeof(utrl[0]));
	if (len)
		cache_cleaninv(buf, len);
	__asm__ volatile("dsb sy" ::: "memory");
	*ocs_out = utrl[0].dw2 & 0xff;
	*status_out = ucd.resp[7];		/* SCSI status in the response UPIU */
	if (*ocs_out) {
		stale = 1;
		return 2;
	}
	if (ucd.resp[0] != 0x21)		/* RESPONSE UPIU */
		return 3;
	return *status_out ? 4 : 0;
}

static uint32_t read_blocks(uint32_t lba, uint32_t count, void *buf)
{
	uint8_t cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };
	uint32_t ocs, st;
	return scsi(0, cdb, sizeof(cdb), buf, count * BLOCK, &ocs, &st);
}

#if defined(BOARD_ROSEMARY)
/*
 * Marker area — attempt #8: the LAST 4 KiB block of `misc` (GPT LBA 0x87).
 * misc's own content (BCAB/bootloader_message) lives in its first 2 KiB;
 * nothing, not even LK, is known to touch the tail. expdb keeps being
 * rewritten by AEE the moment Android boots, and the write channel dies
 * with it, so a tail-of-misc record survives until we read it.
 */
#define TOPRGU		0x10007000UL
#define SPM_BASE	0x10006000UL
#define PCM_WDT_VAL	(SPM_BASE + 0x0024)	/* 32K-tick counter, ticks at 32768 Hz when armed */
#define PCM_WDT_OUT	(SPM_BASE + 0x012C)
#define POWERON_CONFIG	(SPM_BASE + 0x0000)
#define SPM_WAKEUP_STA	(SPM_BASE + 0x0140)
#define SPM_PON_VAL0	(SPM_BASE + 0x0004)
#define SPM_PON_VAL1	(SPM_BASE + 0x0008)
#define SPM_SW_RSV_0	(SPM_BASE + 0x0608)
#define SPM_LATCH_SPARE	(SPM_BASE + 0x089C)	/* PCM_WDT_LATCH_SPARE_0 */
#define RGU_NONRST	(TOPRGU + 0x0020)	/* non-reset regs 0x20..0x2F */

static uint32_t marker_base;	/* expdb first LBA + MARK_OFF/BLOCK */
static uint32_t boot_a_lba;	/* first LBA of GPT `boot_a`, for the readback */
static uint32_t probe_bb;	/* bit i: variant i+1 write+readback verified */
static int mark_win;		/* winning variant 1..3, 0 = none */
static int win_ct1, win_fua;	/* the winning variant's encoding */
static int mark_ok;		/* last ufs_mark() write verified by readback */
static uint64_t sticky_stage;	/* nonzero: only this stage may overwrite */
void ufs_sticky(uint64_t stage_no) { sticky_stage = stage_no; }

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline uint64_t pack32(uintptr_t a, uintptr_t b)
{
	return (uint64_t)rd32(a) | (uint64_t)rd32(b) << 32;
}

static uint32_t wr10(uint32_t lba, void *buf, int ct1, int fua)
{
	/* WRITE(10): transfer length lives in bytes 7..8 (BE), one block. */
	uint8_t cdb[10] = { 0x2a, (uint8_t)(fua ? 0x08 : 0), lba >> 24, lba >> 16,
			   lba >> 8, lba, 0, 0, 1, 0 };
	uint32_t ocs, st;
	scsi_ct1 = ct1;
	uint32_t saved_to = scsi_to_ms;
	scsi_to_ms = 2000;	/* a cache flush can take longer than a read */
	uint32_t rc = scsi(0, cdb, sizeof(cdb), buf, BLOCK, &ocs, &st);
	scsi_ct1 = 1;
	if (!rc) {
		uint8_t sync[10] = { 0x35 };	/* SYNCHRONIZE CACHE(10) */
		rc = scsi(0, sync, sizeof(sync), 0, 0, &ocs, &st);
	}
	scsi_to_ms = saved_to;
	return rc ? rc | 0x100 : 0;
}

static uint64_t rd64k(uintptr_t a)
{
	return *(volatile uint64_t *)a;
}

/* Three write encodings, three sectors, each read back immediately; the
 * survivors are the channel ufs_mark() uses (and their bitmap rides in
 * every record, so the log shows which encoding worked). */
static void probe_writes(void)
{
	static const int ct[3] = { 1, 1, 1 };	/* CT=1 is the only encoding the host takes */
	static const int fua[3] = { 0, 1, 0 };	/* vary FUA instead of a dead CT */

	for (int i = 0; i < 3; i++) {
		zero(data, BLOCK);
		uint64_t *f = (uint64_t *)data;
		f[0] = 0x524f53454d314d31ULL;	/* "ROSEM1M1" */
		f[1] = 0xb10c0000ULL | (uint64_t)(i + 1);	/* "probe" + id */
		f[2] = 0xa5a5a5a5a5a5a5a5ULL;
		uint32_t rc = wr10(marker_base + (uint32_t)i, data, ct[i], fua[i]);
		uint32_t rrc = read_blocks(marker_base + (uint32_t)i, 1, data + BLOCK);
		uint64_t *r = (uint64_t *)(data + BLOCK);
		if (!rc && !rrc && r[0] == f[0] && r[1] == f[1] && r[2] == f[2]) {
			probe_bb |= 1u << i;
			if (!mark_win) {
				mark_win = i + 1;
				win_ct1 = ct[i];
				win_fua = fua[i];
			}
		} else {
			/* All three work on this host; only speak up on a miss. */
			con_hex2("WPROBE", "v=", (uint32_t)(i + 1), "rc/rrc=", (rc << 16) | rrc);
		}
	}
	if (!mark_win)
		fail_code = 5;	/* walk fine, no write encoding landed */
	con_hex2("WPROBE", "bb=", probe_bb, "win=", (uint32_t)mark_win);
}

/* Where the run died: 0 = running/ok, 1..5 = heartbeat's delay code. */
int ufs_failcode(void)
{
	return fail_code;
}

/* One 256-byte record: magic, stage, three caller values, probe bitmap,
 * cntpct tick, TOPRGU 0x00..0x1F (what LK armed — the #3 open question),
 * RGU non-reset regs 0x20..0x2F (who resetted / why), and the SPM/PCM
 * watchdog state (the #7 suspect — PCM_WDT_VAL ticks at 32768 Hz when the
 * secure WDT is armed; a rate-pair of records 3 s apart names the biter).
 * Written at every stage boundary: the last surviving record names the
 * stage a crash died in. Read it from recovery: tools/read-marker.sh (v4).
 * Returns 1 when the channel exists and the write verified, 0 otherwise —
 * heartbeat() turns 0 into the behavioral verdict. */
int ufs_mark(uint64_t stage_no, uint64_t a, uint64_t b, uint64_t c)
{
	if (!mark_win)
		return 0;
	if (sticky_stage && stage_no != sticky_stage)
		return 0;
	zero(data, BLOCK);
	uint64_t *f = (uint64_t *)data;
	f[0] = 0x524f53454d314438ULL;	/* "ROSEM1D8" — v8 layout */
	f[1] = stage_no;
	f[2] = a;
	f[3] = b;
	f[4] = c;
	f[5] = probe_bb;
	f[6] = ticks();
	f[7] = rd64k(TOPRGU + 0x00);	/* MODE | LENGTH<<32 */
	f[8] = rd64k(TOPRGU + 0x08);	/* RST  | (next)<<32 */
	f[9] = rd64k(TOPRGU + 0x10);
	f[10] = rd64k(TOPRGU + 0x18);
	f[11] = rd64k(RGU_NONRST);	/* NONRST_REG[0/1] | NONRST_REG2[0/1] */
	f[12] = rd64k(TOPRGU + 0x28);
	f[13] = pack32(PCM_WDT_VAL, PCM_WDT_OUT);
	f[14] = pack32(POWERON_CONFIG, SPM_WAKEUP_STA);
	f[15] = pack32(SPM_PON_VAL0, SPM_PON_VAL1);
	f[16] = pack32(SPM_SW_RSV_0, SPM_LATCH_SPARE);
	uint32_t lba = marker_base + (uint32_t)(mark_win - 1);
	uint32_t rc = wr10(lba, data, win_ct1, win_fua);
	uint32_t rrc = read_blocks(lba, 1, data + BLOCK);
	uint64_t *r = (uint64_t *)(data + BLOCK);
	mark_ok = !rc && !rrc && r[0] == f[0] && r[1] == f[1];
	con_hex2("MARK", "stage=", (uint32_t)stage_no, "rc/r=", (rc << 16) | rrc);
	return mark_ok;
}

int ufs_chan(void)
{
	return marker_base != 0;
}

int ufs_mark_ok(void)
{
	return mark_ok;
}
#endif /* BOARD_ROSEMARY */

static uint64_t le64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

/* Name the filesystem whose superblock starts at block lba (f2fs/ext4). */
static const char *fs_type(uint32_t lba) __attribute__((unused));
static const char *fs_type(uint32_t lba)
{
	if (read_blocks(lba, 1, data))
		return "read error";
	const uint8_t *sb = data + 1024;
	if (sb[0] == 0x10 && sb[1] == 0x20 && sb[2] == 0xf5 && sb[3] == 0xf2)
		return "f2fs";
	if (sb[56] == 0x53 && sb[57] == 0xef)
		return "ext4";
	return "other";
}

/* One line per GPT entry of at least 64 MiB (name, first LBA, size in MiB (4K
 * blocks)), capped so the write-probe results stay on screen; misc and boot_a
 * always print. */
static void list_partitions(uint32_t entry_lba, uint32_t nent)
{
	static uint8_t ents[128 * 128] __attribute__((aligned(4096)));
	uint32_t blocks = (nent * 128 + BLOCK - 1) / BLOCK;
	if (read_blocks(entry_lba, blocks, ents)) {
		fail_code = 4;
		con_str("UFS PART", "read error");
		return;
	}
	unsigned shown = 0;
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = ents + i * 128;
		uint64_t first = le64(e + 32), last = le64(e + 40);
		if (!first)
			continue;
		char name[17];
		for (int c = 0; c < 16; c++) {
			uint8_t ch = e[56 + 2 * c];
			name[c] = (ch >= 32 && ch < 127) ? ch : (ch ? '?' : 0);
		}
		name[16] = 0;
		int always = streq(name, "boot_a") || streq(name, "misc");
#if defined(BOARD_ROSEMARY)
		if (streq(name, "misc"))
			marker_base = (uint32_t)last - 16;	/* probe band stays inside misc */
#endif
		if (streq(name, "boot_a"))
			boot_a_lba = (uint32_t)first;
		int big = ((last - first + 1) >> 8) >= 64;
		if (!big && !always)
			continue;
		if (big && !always && shown >= 5)
			continue;
		shown++;
		con_hex2(name, "lba=", (uint32_t)first, "MiB=", (uint32_t)((last - first + 1) >> 8));
	}
}

/* ---- v26: scale readback ------------------------------------------------
 * Read a run of blocks in 16-block (64 KiB) transfers, one PRDT entry each,
 * and fold the bytes into a 32-bit FNV-1a over little-endian words — the same
 * value tools/hostsum.py computes over the image on the host. Proves that
 * multi-block DMA returns exactly what fastboot wrote, and how fast.
 */
#define RD_CHUNK	16u			/* 16 x 4 KiB = 64 KiB per command */
#define RD_BUDGET_MS	8000u			/* never fight the watchdog */
static uint8_t rdbuf[RD_CHUNK * BLOCK] __attribute__((aligned(4096)));

static uint32_t fnv_words(uint32_t h, const uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i += 4) {
		uint32_t w = (uint32_t)p[i] | (uint32_t)p[i + 1] << 8 |
		    (uint32_t)p[i + 2] << 16 | (uint32_t)p[i + 3] << 24;
		h = (h ^ w) * 16777619u;
	}
	return h;
}

static void readback_run(uint32_t lba, uint32_t blocks)
{
	uint32_t h = 2166136261u, got = 0, rc = 0;
	uint32_t w0 = 0, w1 = 0;
	uint64_t t0 = ticks();
	for (; got < blocks; got += RD_CHUNK) {
		uint32_t n = blocks - got < RD_CHUNK ? blocks - got : RD_CHUNK;
		rc = read_blocks(lba + got, n, rdbuf);
		if (rc)
			break;
		if (!got) {
			const uint8_t *p = rdbuf;
			w0 = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
			    (uint32_t)p[3] << 24;
			w1 = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 |
			    (uint32_t)p[7] << 24;
		}
		h = fnv_words(h, rdbuf, n * BLOCK);
		if ((ticks() - t0) * 1000 / cntfrq() > RD_BUDGET_MS) {
			got += n;
			break;
		}
	}
	uint64_t ms = (ticks() - t0) * 1000 / cntfrq();
	con_hex2("RDBK", "w0=", w0, "w1=", w1);	/* "ANDROID!" = 0x52444e41 0x2144494f */
	con_hex2("RDBK", "lba=", lba, "blk=", got);
	con_hex2("RDBK", "sum=", h, "ms=", (uint32_t)ms);
	if (rc)
		con_hex2("RDBK", "fail at=", got, "rc=", rc);
}

void test_ufs(void)
{
	con_str("UFS", "milestone 5 probe (read+write)");
	uint32_t cap = ufs_rd(REG_CAP), hcs = ufs_rd(REG_HCS), hce = ufs_rd(REG_HCE);
	last_hcs = hcs;
	con_hex2("UFS", "ver=", ufs_rd(REG_VER), "hcs=", hcs);
	con_hex2("UFS", "hce=", hce, "dbr=", ufs_rd(REG_UTRLDBR));

#if defined(BOARD_ROSEMARY)
	/* v20..v23 evidence (recorded in research/log.md): CT=1 is the only
	 * encoding this host accepts; LUN 0/1 are 4 MiB boot LUs, LUN 2 is
	 * the 64 GB disk; LK's parked list at 0x4C6B9000 is not a decodable
	 * JEDEC UTRD/UCD and replays to OCS 7. No more forensics here. */
	scsi_ct1 = 1;
	scsi_int = 1;
#endif
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		fail_code = 1;
		con_str("UFS", "host not enabled/ready: stop");
		return;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		fail_code = 1;
		con_str("UFS", "requests outstanding: stop");
		return;
	}

	/* Take over the transfer request list: stop, point at ours, run. */
	ufs_wr(REG_UTRLRSR, 0);
	uintptr_t list = (uintptr_t)utrl;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	con_hex2("UFS", "ours=", (uint32_t)list, "rsr=", ufs_rd(REG_UTRLRSR));
	/*
	 * Never ring a doorbell unless the host really uses our list: otherwise
	 * it would execute whatever ABL left in its own slot 0 (maybe a write).
	 */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		fail_code = 1;
		con_str("UFS", "list base not taken: stop");
		return;
	}

	uint32_t ocs = 0, st = 0, rc;
	static const uint8_t tur[6] = { 0x00 };
	/* A first command may report a unit attention; retry a few times. */
	for (int i = 0; i < 3; i++) {
		rc = scsi(0, tur, sizeof(tur), 0, 0, &ocs, &st);
		if (!rc)
			break;
	}
	con_hex2("UFS TUR", "rc=", rc, "ocs/st=", ocs << 8 | st);

	/*
	 * v22 LUN sweep. The v21 surprise: LUN 0 answers CAP with
	 * lastlba=0x3FF blk=0x1000 — a 4 MiB unit (the boot/preloader LU,
	 * whose LBA 0 is erased 0xFF — exactly what RDPROBE kept seeing).
	 * The real storage is another LU; ask all 16 with CT=1 CAPs and
	 * adopt the LU with the biggest capacity.
	 */
	static const uint8_t cap10[10] = { 0x25 };	/* READ CAPACITY(10) */
	uint32_t best_lun = 0, best_cap = 0, best_blk;
	for (uint32_t lun = 0; lun < 16; lun++) {
		scsi_lun = (uint8_t)lun;
		zero(data, BLOCK);
		rc = scsi(scsi_lun, cap10, sizeof(cap10), data, 8, &ocs, &st);
		uint32_t lastlba = be32(data), blk = be32(data + 4);
		if (!rc) {
			if (lastlba > best_cap && lastlba != 0xffffffffu) {
				best_cap = lastlba;
				best_lun = lun;
				best_blk = blk;
			}
		}
	}
	scsi_lun = (uint8_t)best_lun;
	con_hex2("UFS", "bestlun=", best_lun, "lastlba=", best_cap);
	if (!best_cap || best_blk != 0x1000) {
		fail_code = 2;	/* no LU with storage answered (or odd block size) */
		con_str("UFS", "no storage LUN found");
		return;
	}
	(void)best_blk;

	/*
	 * Read-variant probe: which UTRD command encoding does this host
	 * accept? REG_VER went to a panel that never paints, and a wrong
	 * CT (UFS-storage vs plain SCSI — Linux picks per UFSHCI version,
	 * see the MTK patch in ufshcd.c) or I bit rejects the command
	 * before any data moves. Read LBA 0 (protective MBR + GPT header)
	 * under all four; first one that validates wins and stays set for
	 * the whole walk.
	 */
	static const uint8_t rd10[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 2, 0 };
	static const int pv_ct[4] = { 1, 0, 1, 0 };
	static const int pv_i[4] = { 1, 1, 0, 0 };
	int won = -1;
	zero(data, 2 * BLOCK);
	for (int v = 0; v < 4; v++) {
		scsi_ct1 = pv_ct[v];
		scsi_int = pv_i[v];
		rc = scsi(0, rd10, sizeof(rd10), data, 2 * BLOCK, &ocs, &st);
		const uint8_t *gp = data + BLOCK;
		int ok = !rc && data[510] == 0x55 && data[511] == 0xaa &&
		    gp[0] == 'E' && gp[1] == 'F' && gp[2] == 'I' && gp[3] == ' ' &&
		    gp[4] == 'P' && gp[5] == 'A' && gp[6] == 'R' && gp[7] == 'T';
		con_hex2("UFS RDPROBE", "v=", (uint32_t)v, "rc/sig=",
			 (uint32_t)(rc << 8) | data[510]);
		if (ok && won < 0) {
			won = v;
			break;	/* keep the winning bytes in `data` for the walk */
		}
	}
	scsi_ct1 = won >= 0 ? pv_ct[won] : 1;
	scsi_int = won >= 0 ? pv_i[won] : 1;
	if (won < 0) {
		fail_code = 2;	/* transport dead: every encoding failed */
		con_str("UFS", "all read variants failed");
		return;
	}
	con_hex2("UFS MBR", "sig=", data[510] | data[511] << 8, "type=", data[450]);
	const uint8_t *gpt = data + BLOCK;
	char sig[9];
	for (int i = 0; i < 8; i++)
		sig[i] = (gpt[i] >= 32 && gpt[i] < 127) ? gpt[i] : '.';
	sig[8] = 0;
	con_str("UFS GPT", sig);
	uint32_t nent = gpt[80] | gpt[81] << 8 | gpt[82] << 16, esz = gpt[84] | gpt[85] << 8;
	uint32_t elba = gpt[72] | gpt[73] << 8;
	con_hex2("UFS GPT", "entries=", nent, "lba=", elba);
	if (esz != 128 || nent > 128) {
		fail_code = 3;	/* GPT header parsed as garbage */
		return;
	}
	list_partitions(elba, nent);
	/* v26 scale read: the first 16 MiB of the very partition fastboot
	 * wrote — same image, so the host can recompute `sum` over it. */
	if (boot_a_lba)
		readback_run(boot_a_lba, 4096);	/* 4096 x 4 KiB = 16 MiB */
#if defined(BOARD_ROSEMARY)
	con_hex2("MARK", "base=", marker_base, 0, 0);
	if (!marker_base)
		fail_code = 4;	/* entries unreadable or no expdb entry */
	if (marker_base) {
		/* v23 persistence check: read the band BEFORE rewriting it.
		 * A ROSEM1D8-here names the stage the last boot reached on
		 * disk — proof the channel survives real power cycles. */
		static const uint64_t mag = 0x524f53454d314438ULL;	/* ROSEM1D8 */
		uint64_t m_stg = 0, m_a = 0, m_b = 0;
		for (uint32_t i = 0; i < 3; i++) {
			zero(data, BLOCK);
			uint32_t rrc = read_blocks(marker_base + i, 1, data);
			uint64_t *f = (uint64_t *)data;
			uint32_t stg = (!rrc && f[0] == mag) ? (uint32_t)f[1] : 0xee;
			con_hex2("MPREV", "v=", i + 1, "stg=", stg);
			if (stg != 0xee) {
				m_stg = f[1];
				m_a = f[2];	/* newest surviving record's payload */
				m_b = f[3];
			}
		}
		if (m_stg) {	/* v29: a 0x1B record = the v29 trap's ELR/ESR */
			con_hex("MPREV a", m_a);	/* newest record's ELR/PC */
			con_hex("MPREV b", m_b);	/* newest record's ESR */
		}
		probe_writes();	/* find a write encoding that actually lands */
		ufs_mark(20, hcs, ufs_rd(REG_VER), nent);	/* stage 20 */
	}
#endif
}
