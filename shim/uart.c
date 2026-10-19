/*
 * 16550-compatible early console for boards that define BOARD_UART_BASE.
 *
 * sweet: no UART in the shim (SPI-wired debug, see NOTES.md) — every entry
 * point is a no-op.
 *
 * rosemary apuart0: mediatek,mt6577-uart, registers are the classic 16550
 * set word-spaced by 4. Baud clock = topckgen uart_sel whose default parent
 * is clk26m (clk-mt6785.c uart_parents[0], default index 0); bus clock =
 * infracfg_ao UART0_CG (gate SET@+0x80 shift 22). 115200 stays in the
 * integer-divisor range of 8250_mtk (baud <= 115200 -> uart_get_divisor),
 * so DLL = 26MHz/(16*115200) = 14 (0.8% fast, harmless).
 */
#include <stdint.h>
#include "board.h"
#include "uart.h"

#ifdef UART_BASE

#define REG_RBR		0x00	/* R: data in  / W: data out */
#define REG_IER		0x04
#define REG_FCR		0x08
#define REG_LCR		0x0c
#define REG_LSR		0x14
#define LSR_THRE	0x20
#define LCR_DLAB	0x80

static inline uint32_t urd(uint32_t off) { return *(volatile uint32_t *)(UART_BASE + off); }
static inline void uwr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(UART_BASE + off) = v; }

void uart_init(void)
{
	/* bus clock on (harmless if LK already enabled it) */
	*(volatile uint32_t *)UART_CG_SET = 1u << UART_CG_BIT;
	for (int i = 0; i < 100000 && !(*(volatile uint32_t *)UART_CG_STA & (1u << UART_CG_BIT)); i++)
		;

	uwr(REG_IER, 0);
	uwr(REG_LCR, LCR_DLAB);			/* divisor latch on */
	uwr(REG_RBR, UART_CLK / 16 / 115200);	/* DLL = 14 */
	uwr(REG_IER, 0);			/* DLM */
	uwr(REG_LCR, 0x03);			/* 8n1, DLAB off */
	uwr(REG_FCR, 0x07);			/* enable + clear + reset RX/TX FIFOs */
}

void uart_putc(char c)
{
	for (int i = 0; i < 1000000 && !(urd(REG_LSR) & LSR_THRE); i++)
		;
	uwr(REG_RBR, (uint32_t)(uint8_t)c);
}

void uart_puts(const char *s)
{
	while (*s)
		uart_putc(*s++);
}

#else /* no UART on this board */

void uart_init(void) {}
void uart_putc(char c) { (void)c; }
void uart_puts(const char *s) { (void)s; }

#endif
