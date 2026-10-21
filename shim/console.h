#pragma once
#include <stdint.h>
#include "board.h"

#define RED	0xffff0000U
#define BLUE	0xff0000a0U
#define WHITE	0xffffffffU
#define YELLOW	0xffffff00U
#define GREEN	0xff00ff00U
#define BLACK	0xff000000U

/* Framebuffer binding: starts at the board defaults above; the shim may
 * re-point it (rosemary reads LK's atag,videolfb from the FDT at runtime). */
extern volatile uint32_t *con_fb;
extern unsigned con_w, con_h, con_stride;

void con_rebind(uintptr_t base, unsigned w, unsigned h, unsigned stride);
/* first text row y-position (rosemary reserves the top for the color bars) */
void con_set_top(unsigned top);

void con_clear(uint32_t bg);
void con_skip(void);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
/* big bottom-band digits: brush v as nd hex glyphs; cleared with bg first */
void con_big_hex(uint64_t v, int nd, uint32_t fg, uint32_t bg);
/* v31 probe dash: literal rectangle at pixel precision, text grid untouched */
void con_dash(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t c);
/* one status line moved to row row_no and painted there */
void con_line(int row_no, const char *label, const char *a, uint32_t va,
	      const char *b, uint32_t vb);
void con_set_row(int r);
int con_get_row(void);
