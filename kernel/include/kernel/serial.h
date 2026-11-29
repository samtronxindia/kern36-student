/* 16550 UART. Implemented by DRIVERS (kernel/drivers/serial.c). */
#ifndef KERNEL_SERIAL_H
#define KERNEL_SERIAL_H
#include <stddef.h>
/* Probe COM1 (loopback test); on success configure 115200 8N1 and register as a printk sink
 * with replaces_early=1. Returns 0 if a UART is present, -1 if not (real Nitro 5: none). */
int serial_init(void);
void serial_putc(char c);
void serial_write(const char *s, size_t len);
int serial_getc(void); /* -1 if no byte waiting */
/* Additions (I/O, for the terminal). */
void serial_write_raw(const char *s, size_t len); /* no "\n" -> "\r\n" translation */
int serial_present(void);
/* Deliver received bytes to fn (NULL: back to polled serial_getc). The first call enables
 * the 16550 receive-data interrupt on ISA IRQ4; fn then runs in interrupt context. Returns
 * 1 if the interrupt is in use, 0 if the caller must call serial_poll_rx() periodically. */
int serial_set_rx_hook(void (*fn)(char c));
void serial_poll_rx(void);             /* pass waiting bytes to the hook (fallback path) */
#endif
