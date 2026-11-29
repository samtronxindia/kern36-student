/* K36FS - environment abstraction.
 *
 * This is the ONLY place where the library touches its environment. Every other library
 * source includes this header (through kfs_internal.h) and never includes libc or kernel
 * headers itself. Two environments exist:
 *
 *   KFS_KERNEL defined  -> kern36 kernel: kmalloc/kfree, kprintf, panic, kernel/string.h
 *   otherwise           -> a hosted C environment (mkfs/fsck/tests): malloc, stdio, abort
 *
 * The library needs: allocation (kfs_malloc/kfs_zalloc/kfs_free), the mem and str functions
 * named below (memcpy, memmove, memset, memcmp, strlen, strnlen), formatted output into a
 * buffer (kfs_snprintf, kfs_vsnprintf), a log sink (kfs_log) and a fatal-error hook (kfs_panic). No floating
 * point and no 128-bit arithmetic is used anywhere, so no compiler runtime helpers are needed.
 */
#ifndef KFS_PORT_H
#define KFS_PORT_H
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
/* The on-disk format is little-endian and the code accesses fields directly. A big-endian
 * port would wrap every on-disk field access in le*_to_cpu() helpers. */
#error "K36FS currently requires a little-endian CPU"
#endif

#ifdef KFS_KERNEL
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>

static inline void *kfs_malloc(size_t n) { return kmalloc(n); }
static inline void *kfs_zalloc(size_t n) { return kzalloc(n); }
static inline void kfs_free(void *p) { kfree(p); }
#define kfs_snprintf ksnprintf
#define kfs_vsnprintf kvsnprintf
#define kfs_log(...) kprintf(__VA_ARGS__)
#define kfs_panic(...) panic(__VA_ARGS__)

#else /* hosted */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Host builds: tools and tests may set this to silence library diagnostics. */
extern int kfs_log_quiet;
static inline void *kfs_malloc(size_t n) { return malloc(n); }
static inline void *kfs_zalloc(size_t n) { return calloc(1, n); }
static inline void kfs_free(void *p) { free(p); }
#define kfs_snprintf snprintf
#define kfs_vsnprintf vsnprintf
#define kfs_log(...) do { if (!kfs_log_quiet) fprintf(stderr, __VA_ARGS__); } while (0)
#define kfs_panic(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); abort(); } while (0)
#endif

/* Internal invariants only (never on-disk data: bad on-disk data returns KFS_ECORRUPT). */
#define KFS_ASSERT(c) do { if (!(c)) kfs_panic("k36fs: assertion failed: %s (%s:%d)", \
                                               #c, __FILE__, __LINE__); } while (0)
#endif
