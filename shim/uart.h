#pragma once
/* Early serial console (rosemary apuart0; no-op on boards without
 * BOARD_UART_BASE). Weak-linked: a host build of console.c without uart.c
 * just skips the mirror. */
void uart_init(void);
void uart_putc(char c);
void uart_puts(const char *s);
