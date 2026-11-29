/* kprintf, panic, output sinks and the kernel log ring read by dmesg. Single-CPU for now:
 * output is serialised by disabling interrupts around the write, no spinlock yet. */
#include <kernel/printk.h>
#include <kernel/console.h>
#include <kernel/string.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/timer.h>
#include <stdint.h>

struct out { char *buf; size_t cap, pos; };
static void emit(struct out *o, char c) { if (o->pos + 1 < o->cap) o->buf[o->pos] = c; o->pos++; }

static void emit_num(struct out *o, uint64_t v, unsigned base, int upper, int neg,
                     int width, int left, int zero) {
    char tmp[24]; int n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do { tmp[n++] = digits[v % base]; v /= base; } while (v);
    int total = n + (neg ? 1 : 0);
    if (!left && !zero) for (int i = total; i < width; i++) emit(o, ' ');
    if (neg) emit(o, '-');
    if (!left && zero) for (int i = total; i < width; i++) emit(o, '0');
    while (n) emit(o, tmp[--n]);
    if (left) for (int i = total; i < width; i++) emit(o, ' ');
}

int kvsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    struct out o = { buf, cap, 0 };
    for (; *fmt; fmt++) {
        if (*fmt != '%') { emit(&o, *fmt); continue; }
        fmt++;
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        for (;; fmt++) {
            if (*fmt == '-') left = 1; else if (*fmt == '0') zero = 1; else break;
        }
        if (*fmt == '*') { width = va_arg(ap, int); fmt++; }
        else while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == '.') {
            fmt++; prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        while (*fmt == 'l') { lng++; fmt++; }
        if (*fmt == 'z') { lng = 2; fmt++; }
        switch (*fmt) {
        case 'c': emit(&o, (char)va_arg(ap, int)); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = (int)(prec >= 0 ? strnlen(s, (size_t)prec) : strlen(s));
            if (!left) for (int i = len; i < width; i++) emit(&o, ' ');
            for (int i = 0; i < len; i++) emit(&o, s[i]);
            if (left) for (int i = len; i < width; i++) emit(&o, ' ');
            break;
        }
        case 'd': case 'i': {
            int64_t v = lng ? va_arg(ap, int64_t) : va_arg(ap, int);
            emit_num(&o, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, 10, 0, v < 0, width, left, zero);
            break;
        }
        case 'u': case 'x': case 'X': {
            uint64_t v = lng ? va_arg(ap, uint64_t) : va_arg(ap, unsigned);
            emit_num(&o, v, *fmt == 'u' ? 10 : 16, *fmt == 'X', 0, width, left, zero);
            break;
        }
        case 'p':
            emit(&o, '0'); emit(&o, 'x');
            emit_num(&o, (uint64_t)va_arg(ap, void *), 16, 0, 0, 16, 0, 1);
            break;
        case '%': emit(&o, '%'); break;
        case 0: fmt--; break;
        default: emit(&o, '%'); emit(&o, *fmt); break;
        }
    }
    if (cap) buf[o.pos < cap ? o.pos : cap - 1] = 0;
    return (int)o.pos;
}

int ksnprintf(char *buf, size_t cap, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int n = kvsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

#define MAX_SINKS 4
static printk_sink_t sinks[MAX_SINKS];
static int nsinks;
static int early_enabled = 1;

static void early_write(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        outb(0xE9, (uint8_t)s[i]);                       /* QEMU debugcon */
        if (s[i] == '\n') { for (int t = 0; t < 10000 && !(inb(0x3FD) & 0x20); t++) ; outb(0x3F8, '\r'); }
        for (int t = 0; t < 10000 && !(inb(0x3FD) & 0x20); t++) ; /* bounded: no UART on the laptop */
        outb(0x3F8, (uint8_t)s[i]);
    }
}

int printk_register_sink(printk_sink_t sink, int replaces_early) {
    if (nsinks >= MAX_SINKS) return -1;
    sinks[nsinks++] = sink;
    if (replaces_early) early_enabled = 0;
    return 0;
}

/* ---- the kernel log (dmesg) ----------------------------------------------------------
 * Every byte written by kprintf/kputs is also appended to klog[], a ring of KLOG_SIZE
 * bytes in .bss (so it works from the first message, long before the heap exists). Each
 * line starts with "[seconds.microseconds] " (time since boot, 0 before the timer is
 * calibrated), as on Linux. Only the log gets the prefix; the console and the serial port
 * print exactly what the caller wrote. Callers hold interrupts off (write_all). */
static char klog[KLOG_SIZE];
static uint64_t klog_pos;              /* bytes ever written; klog[klog_pos % KLOG_SIZE] is next */
static int klog_midline;

static void klog_putc(char c) {
    klog[klog_pos % KLOG_SIZE] = c;
    klog_pos++;
}

static void klog_write(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (!klog_midline) {
            char ts[32];
            uint64_t us = timer_ns() / 1000;
            int n = ksnprintf(ts, sizeof ts, "[%5lu.%06lu] ", us / 1000000, us % 1000000);
            for (int k = 0; k < n && k < (int)sizeof ts - 1; k++) klog_putc(ts[k]);
            klog_midline = 1;
        }
        klog_putc(s[i]);
        if (s[i] == '\n') klog_midline = 0;
    }
}

char *klog_snapshot(size_t *len) {
    char *out = kmalloc(KLOG_SIZE + 1);
    if (!out) return NULL;
    uint64_t f = irq_save();
    uint64_t end = klog_pos;
    uint64_t start = end > KLOG_SIZE ? end - KLOG_SIZE : 0;
    size_t n = 0;
    for (uint64_t i = start; i < end; i++) out[n++] = klog[i % KLOG_SIZE];
    irq_restore(f);
    out[n] = 0;
    size_t skip = 0;
    if (start > 0) {                   /* wrapped: drop the partial first line */
        while (skip < n && out[skip] != '\n') skip++;
        if (skip < n) skip++;
        memmove(out, out + skip, n - skip + 1);
    }
    *len = n - skip;
    return out;
}

static void write_all(const char *s, size_t len) {
    uint64_t f = irq_save();
    klog_write(s, len);
    if (early_enabled) early_write(s, len);
    for (int i = 0; i < nsinks; i++) sinks[i](s, len);
    irq_restore(f);
}

void kputs(const char *s) { write_all(s, strlen(s)); }

int kprintf(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    write_all(buf, strlen(buf));
    return n;
}

void panic(const char *fmt, ...) {
    char buf[512];
    irq_disable();
    va_list ap; va_start(ap, fmt);
    kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    console_vt_switch(0);   /* kernel messages are on the first console: show it */
    kputs("\n*** KERNEL PANIC: "); kputs(buf); kputs("\n");
    for (;;) cpu_halt();
}
