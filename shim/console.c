/*
 * Minimal text console on the boot splash framebuffer. With the MMU off
 * every access is Device memory, so stay aligned (-mstrict-align).
 *
 * Every glyph is also mirrored to the weak uart hook (early serial console
 * on rosemary; absent elsewhere), so a board whose panel does not scan out
 * still produces readable output.
 */
#include "console.h"
#include "font.h"
#include "uart.h"

#define SCALE		3
#define CH_W		(8 * SCALE)
#define CH_H		(16 * SCALE)
#define MARGIN		24
#define LABEL_COLS	8

volatile uint32_t *con_fb = (volatile uint32_t *)FB_BASE;
unsigned con_w = FB_W;
unsigned con_h = FB_H;
unsigned con_stride = FB_STRIDE;
static unsigned con_top = MARGIN;
static uint32_t con_bg;
static int row;

/* Mirror to serial: uart.c is always linked into the shim (a no-op build on
 * boards without a UART), and host_test.c supplies its own stubs. Never take
 * a weak-reference here: clang routes the address of a weak symbol through
 * the GOT, whose slot would hold a link-time VA — wrong at runtime in an
 * image linked at 0 and loaded anywhere (and a route the ABS64 check
 * doesn't cover). */

void con_rebind(uintptr_t base, unsigned w, unsigned h, unsigned stride)
{
	con_fb = (volatile uint32_t *)base;
	con_w = w;
	con_h = h;
	con_stride = stride;
}

void con_set_top(unsigned top)
{
	con_top = top;
	row = 0;
}

void con_clear(uint32_t bg)
{
	for (unsigned y = 0; y < con_h; y++) {
		volatile uint32_t *line = con_fb + y * (con_stride / 4);
		for (unsigned x = 0; x < con_w; x++)
			line[x] = bg;
	}
	con_bg = bg;
	row = 0;
}

static void put_char(int col, char ch, uint32_t fg)
{
	uart_putc(ch);
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	int x0 = MARGIN + col * CH_W, y0 = con_top + row * CH_H;
	if (x0 + CH_W > (int)con_w || y0 + CH_H > (int)con_h)
		return;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : con_bg;
			for (int sy = 0; sy < SCALE; sy++) {
				volatile uint32_t *p = con_fb + (y0 + gy * SCALE + sy) * (con_stride / 4)
						       + x0 + gx * SCALE;
				for (int sx = 0; sx < SCALE; sx++)
					p[sx] = c;
			}
		}
}

static void con_nl(void)
{
	uart_putc('\n');
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

void con_skip(void)
{
	row++;
	con_nl();
}

void con_str(const char *label, const char *s)
{
	put_str(0, label, YELLOW);
	put_str(LABEL_COLS, s, WHITE);
	row++;
	con_nl();
}

void con_hex(const char *label, uint64_t v)
{
	char buf[17];
	fmt_hex(buf, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9];
	int col = put_str(0, label, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, YELLOW);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	if (b) {
		col = put_str(col + 1, b, YELLOW);
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
	}
	row++;
	con_nl();
}

/* ---- Big 3x5 dot-matrix hex band (for phone-screen readout: the serial
 * console and the DRAM backchannel are both dead ends, but the panel is
 * alive — the shim paints its live state where the user's eyes are the
 * UART). Band sits at the bottom of the frame; cell = 24 px, a digit is
 * 72x120 px, and 8 digits span 8*(3+1)*24 = 768 px. */

#define BIG_CELL	24
#define BIG_YS		(con_h - BIG_CELL * 5 - 48)

static const unsigned char big35[16][5] = {
	{7, 5, 5, 5, 7},	/* 0 */
	{2, 2, 2, 2, 2},	/* 1 */
	{7, 1, 7, 4, 7},	/* 2 */
	{7, 1, 7, 1, 7},	/* 3 */
	{5, 5, 7, 1, 1},	/* 4 */
	{7, 4, 7, 1, 7},	/* 5 */
	{7, 4, 7, 5, 7},	/* 6 */
	{7, 1, 1, 1, 1},	/* 7 */
	{7, 5, 7, 5, 7},	/* 8 */
	{7, 5, 7, 1, 7},	/* 9 */
	{7, 5, 7, 5, 5},	/* A */
	{6, 5, 6, 5, 6},	/* B */
	{7, 4, 4, 4, 7},	/* C */
	{6, 5, 5, 5, 6},	/* D */
	{7, 4, 7, 4, 7},	/* E */
	{7, 4, 7, 4, 4},	/* F */
};

static void rect_fill(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t c)
{
	for (unsigned yy = y; yy < y + h && yy < con_h; yy++) {
		volatile uint32_t *line = con_fb + yy * (con_stride / 4) + x;
		for (unsigned xx = 0; xx < w && x + xx < con_w; xx++)
			line[xx] = c;
	}
}

void con_big_hex(uint64_t v, int nd, uint32_t fg, uint32_t bg)
{
	rect_fill(0, BIG_YS - 24, con_w, con_h - BIG_YS + 24, bg);
	unsigned x = MARGIN;
	unsigned yb = BIG_YS;
	for (int d = 0; d < nd; d++) {
		unsigned n = (unsigned)((v >> (4 * (nd - 1 - d))) & 0xf);
		for (int r = 0; r < 5; r++) {
			unsigned mask = big35[n][r];
			for (int c = 0; c < 3; c++)
				if (mask & (4u >> c))
					rect_fill(x + c * BIG_CELL, yb + r * BIG_CELL,
						  BIG_CELL - 2, BIG_CELL - 2, fg);
		}
		x += 4 * BIG_CELL;
	}
}

/* One status line pinned to row row_no: label, then name=xxxxxxxx pairs. */
void con_line(int row_no, const char *label, const char *a, uint32_t va,
	      const char *b, uint32_t vb)
{
	char buf[17];
	int col = put_str(0, label, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, YELLOW);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	col = put_str(col + 1, b, YELLOW);
	fmt_hex(buf, vb, 8);
	put_str(col, buf, WHITE);
	row = row_no;
}

/* v31 probe dash: literal rectangle at pixel precision, text grid untouched */
void con_dash(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t c)
{
	rect_fill(x, y + 1, w, h, c);
}

void con_set_row(int r)
{
	row = r;
}

/* v42: save the console's flowing row around pinned-row writes so the
 * loader's BA pins don't reflow everything printed after them. */
int con_get_row(void)
{
	return row;
}
