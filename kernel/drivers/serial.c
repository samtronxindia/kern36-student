/* 16550 UART driver for COM1 (I/O port 0x3F8).
 *
 * Polled only: the console path must work with interrupts off and before the IDT exists.
 * The Acer Nitro 5 has NO legacy UART: on real hardware the port range 0x3F8-0x3FF is not
 * decoded by anything, reads return 0xFF (floating bus) and writes vanish. Every wait in
 * this file is therefore bounded, and serial_init() probes before it claims the device.
 *
 * Register map (PC16550D datasheet, "Register summary"):
 *   +0 RBR/THR (DLL when LCR.DLAB=1)   +1 IER (DLM when DLAB=1)   +2 IIR/FCR
 *   +3 LCR   +4 MCR   +5 LSR   +6 MSR   +7 SCR (scratch)
 */
#include <kernel/serial.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/printk.h>
#include <stdint.h>

#define COM1 0x3F8
#define REG_DATA 0
#define REG_IER  1
#define REG_FCR  2
#define REG_LCR  3
#define REG_MCR  4
#define REG_LSR  5
#define REG_SCR  7

#define LSR_DR   0x01 /* data ready */
#define LSR_THRE 0x20 /* transmit holding register empty */

/* ~1 us per io_wait() (port 0x80 write); 20000 polls is generous for one byte at
 * 115200 baud (~87 us) even with the 16-byte FIFO full. */
#define TX_SPIN 20000

static int uart_present;
static int tx_timeouts;

static inline void reg_w(int r, uint8_t v) { outb((uint16_t)(COM1 + r), v); }
static inline uint8_t reg_r(int r) { return inb((uint16_t)(COM1 + r)); }

/* Returns 1 if a 16550-compatible UART answers at COM1. */
static int uart_probe(void) {
    /* 1. Floating bus check: an absent device reads back as all ones. */
    if (reg_r(REG_LSR) == 0xFF && reg_r(REG_IER) == 0xFF)
        return 0;
    /* 2. Scratch register round trip (present on 16450 and later). */
    reg_w(REG_SCR, 0x5A);
    if (reg_r(REG_SCR) != 0x5A) return 0;
    reg_w(REG_SCR, 0xA5);
    if (reg_r(REG_SCR) != 0xA5) return 0;
    /* 3. Loopback test (MCR bit 4): TX is wired to RX internally, nothing leaves the chip. */
    reg_w(REG_IER, 0x00);                 /* no interrupts */
    reg_w(REG_LCR, 0x80);                 /* DLAB on */
    reg_w(REG_DATA, 0x01);                /* divisor 1 = 115200 baud (1.8432 MHz / 16) */
    reg_w(REG_IER, 0x00);
    reg_w(REG_LCR, 0x03);                 /* 8N1, DLAB off */
    reg_w(REG_FCR, 0x07);                 /* enable + clear both FIFOs */
    reg_w(REG_MCR, 0x1E);                 /* loopback, OUT1, OUT2, RTS */
    for (int i = 0; i < 64 && (reg_r(REG_LSR) & LSR_DR); i++) /* drain stale bytes */
        (void)reg_r(REG_DATA);
    reg_w(REG_DATA, 0xAE);
    int ok = 0;
    for (int t = 0; t < TX_SPIN; t++) {
        if (reg_r(REG_LSR) & LSR_DR) { ok = reg_r(REG_DATA) == 0xAE; break; }
        io_wait();
    }
    return ok;
}

static void serial_sink(const char *s, size_t len) { serial_write(s, len); }

int serial_init(void) {
    if (!uart_probe()) {
        uart_present = 0;
        /* The early printk path still pokes 0x3F8 with bounded waits; harmless when absent. */
        return -1;
    }
    /* Normal operation: 115200 8N1 (already set above), FIFOs enabled with 14-byte RX
     * trigger, DTR+RTS+OUT2. OUT2 gates the IRQ line on PCs; IER stays 0 (polled). */
    reg_w(REG_FCR, 0xC7);
    reg_w(REG_MCR, 0x0B);
    uart_present = 1;
    printk_register_sink(serial_sink, 1);
    kprintf("serial: 16550 UART at COM1 0x3f8, 115200 8N1, FIFO on\n");
    return 0;
}

static void raw_putc(uint8_t c) {
    int t = 0;
    while (!(reg_r(REG_LSR) & LSR_THRE)) {
        if (++t >= TX_SPIN) {
            /* A wedged UART (or one that vanished) must not stall the kernel: after a few
             * timeouts stop talking to it entirely. */
            if (++tx_timeouts > 8) uart_present = 0;
            return;
        }
        cpu_pause();
    }
    reg_w(REG_DATA, c);
}

void serial_putc(char c) {
    if (!uart_present) return;
    if (c == '\n') raw_putc('\r');
    raw_putc((uint8_t)c);
}

void serial_write(const char *s, size_t len) {
    for (size_t i = 0; i < len && uart_present; i++) serial_putc(s[i]);
}

int serial_getc(void) {
    if (!uart_present) return -1;
    if (!(reg_r(REG_LSR) & LSR_DR)) return -1;
    return reg_r(REG_DATA);
}

int serial_present(void) { return uart_present; }

void serial_write_raw(const char *s, size_t len) {
    for (size_t i = 0; i < len && uart_present; i++) raw_putc((uint8_t)s[i]);
}

/* ---- receive interrupt (used by the terminal) ----
 * IER bit 0 = "received data available" interrupt. Reading RBR until LSR.DR is clear both
 * collects the data and clears the interrupt condition (PC16550D, "Interrupt Identification
 * Register"); OUT2 (MCR bit 3, set in serial_init) gates the UART's IRQ line onto the bus. */
static void (*rx_hook)(char c);
static int rx_irq_registered = -1;   /* -1 not tried, 0 failed, 1 registered */

void serial_poll_rx(void) {
    if (!uart_present || !rx_hook) return;
    for (int i = 0; i < 64 && (reg_r(REG_LSR) & LSR_DR); i++) rx_hook((char)reg_r(REG_DATA));
}

static void serial_irq(struct interrupt_frame *f, void *ctx) {
    (void)f; (void)ctx;
    if (!uart_present) return;
    if (!rx_hook) {
        reg_w(REG_IER, 0x00);   /* nobody listening: back to polled mode */
        return;
    }
    serial_poll_rx();
}

int serial_set_rx_hook(void (*fn)(char c)) {
    if (!uart_present) return 0;
    uint64_t fl = irq_save();
    rx_hook = fn;
    if (fn && rx_irq_registered < 0)
        rx_irq_registered = irq_register_isa(4, serial_irq, 0) >= 0 ? 1 : 0;
    reg_w(REG_IER, fn && rx_irq_registered == 1 ? 0x01 : 0x00);
    if (fn) serial_poll_rx();   /* bytes that arrived before the hook */
    irq_restore(fl);
    return rx_irq_registered == 1;
}
