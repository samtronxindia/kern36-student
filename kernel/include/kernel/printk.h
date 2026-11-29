/* Kernel logging. Owned by the skeleton (kernel/lib/printk.c). */
#ifndef KERNEL_PRINTK_H
#define KERNEL_PRINTK_H
#include <stdarg.h>
#include <stddef.h>

/* Supports: %c %s %d %i %u %x %X %p %%, length mods l ll z, flags '-' '0', width, .precision for %s. */
int kvsnprintf(char *buf, size_t cap, const char *fmt, va_list ap);
int ksnprintf(char *buf, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kputs(const char *s); /* no newline appended */

/* Output sinks. Until a sink is registered kprintf writes to the early debug output
 * (COM1 0x3F8 polled without init + QEMU debugcon 0xE9). Registering a sink with
 * replaces_early=1 turns the early output off (the real serial driver does this). */
typedef void (*printk_sink_t)(const char *s, size_t len);
int printk_register_sink(printk_sink_t sink, int replaces_early); /* 0 ok, -1 full (max 4) */

/* The kernel log (dmesg): everything printed since boot, kept in a 128 KiB ring buffer in
 * memory as well as written to the sinks, each line prefixed with "[seconds.micros] ".
 * klog_snapshot returns a kmalloc'ed, NUL-terminated copy (oldest first, starting at a
 * line boundary once the ring has wrapped) and its length, or NULL if out of memory. Used
 * by k36_kinfo(K36_KINFO_KLOG). */
#define KLOG_SIZE (128 * 1024)
char *klog_snapshot(size_t *len);

__attribute__((noreturn)) void panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define KASSERT(c) do { if (!(c)) panic("assert failed: %s (%s:%d)", #c, __FILE__, __LINE__); } while (0)
#endif
