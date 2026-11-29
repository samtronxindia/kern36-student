/* ackern36.h - ACPICA platform header for kern36 (NOT part of upstream ACPICA).
 *
 * Selected by the one-line patch to source/include/platform/acenv.h (see README.kern36),
 * which includes this file when _KERN36 is defined (acpica.mk passes -D_KERN36). It tells
 * ACPICA what the kernel environment looks like: 64-bit, no C library (we supply the few
 * string/ctype functions it needs), spinlocks are irq_save() flags, the FACS global lock
 * uses the standard x86 cmpxchg protocol (ACPI 6.5 5.2.10.1), and the ACPICA object caches
 * are its own (ACPI_USE_LOCAL_CACHE) on top of AcpiOsAllocate.
 *
 * The kernel half of the contract (every AcpiOs* function) is kernel/acpi/osl.c. */
#ifndef __ACKERN36_H__
#define __ACKERN36_H__

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <kernel/string.h>      /* memcpy memmove memset memcmp strlen strcmp strncmp strncpy strchr */

#define ACPI_MACHINE_WIDTH          64
#define ACPI_USE_SYSTEM_CLIBRARY    /* do not build utclib.c's memcpy/strlen: the kernel has them */
#define ACPI_USE_DO_WHILE_0
#define ACPI_USE_LOCAL_CACHE        /* ACPICA's own object caches (utcache.c) */
#define ACPI_USE_GPE_POLLING        /* AcpiUpdateAllGpes etc. are available */
#define ACPI_IGNORE_PACKAGE_RESOLUTION_ERRORS

/* Multi-threaded: deferred work (Notify handlers, GPE methods, EC queries) runs on a kernel
 * thread, user processes evaluate methods through k36_kinfo, so ACPICA's mutexes matter.
 * ACPICA's mutexes are built on our semaphores (ACPI_MUTEX_TYPE default = binary semaphore). */
#define ACPI_SPINLOCK               void *
#define ACPI_SEMAPHORE              void *
#define ACPI_CPU_FLAGS              uint64_t
#define ACPI_UINTPTR_T              uintptr_t
#define ACPI_TO_INTEGER(p)          ((uintptr_t)(p))
#define ACPI_OFFSET(d, f)           __builtin_offsetof(d, f)

#define ACPI_STRUCT_INIT(field, value)  .field = value

/* Cache flush before entering a sleep state (ACPI 6.5 16.1.6): WBINVD. */
#define ACPI_FLUSH_CPU_CACHE()      __asm__ volatile("wbinvd" ::: "memory")

/* FACS global lock (shared with SMM firmware / the EC firmware). The algorithm is the one
 * given in the ACPI spec, implemented in kernel/acpi/osl.c. */
struct acpi_table_facs;
int kern36_acpi_acquire_global_lock(void *facs);
int kern36_acpi_release_global_lock(void *facs);
#define ACPI_ACQUIRE_GLOBAL_LOCK(FacsPtr, Acquired) \
    ((Acquired) = (UINT8)kern36_acpi_acquire_global_lock(FacsPtr))
#define ACPI_RELEASE_GLOBAL_LOCK(FacsPtr, Pending) \
    ((Pending) = (UINT8)kern36_acpi_release_global_lock(FacsPtr))

/* The C library functions ACPICA uses that the kernel does not have; implemented in
 * kernel/acpi/acpica_libc.c under kern36-specific names so they never clash with a later
 * kernel/lib/string.c addition. */
#define strstr      kern36_acpi_strstr
#define strcpy      kern36_acpi_strcpy
#define strcat      kern36_acpi_strcat
#define strncat     kern36_acpi_strncat
#define strtoul     kern36_acpi_strtoul
char *kern36_acpi_strstr(const char *h, const char *n);
char *kern36_acpi_strcpy(char *d, const char *s);
char *kern36_acpi_strcat(char *d, const char *s);
char *kern36_acpi_strncat(char *d, const char *s, size_t n);
unsigned long kern36_acpi_strtoul(const char *s, char **end, int base);

/* ACPICA's own printf engine (utilities/utprint.c) defines these globally; rename them so
 * the kernel namespace stays free of plain libc names. AcpiOsVprintf uses it. */
#define vsnprintf   kern36_acpi_vsnprintf
#define snprintf    kern36_acpi_snprintf
#define sprintf     kern36_acpi_sprintf
/* Declared here because acclib.h, which has the prototypes, is not included when
 * ACPI_USE_SYSTEM_CLIBRARY is defined; the size type is ACPI_SIZE (64-bit). (gcc 14 and later reject a call with no prototype.) */
int kern36_acpi_vsnprintf(char *s, unsigned long long size, const char *fmt, __builtin_va_list args);
int kern36_acpi_snprintf(char *s, unsigned long long size, const char *fmt, ...);
int kern36_acpi_sprintf(char *s, const char *fmt, ...);
/* (printf/vprintf are application-only in utprint.c, and renaming "printf" would break
 * __attribute__((format(printf, ...))) in kernel headers.) */

/* ctype (ASCII only; ACPI names and strings are ASCII). Functions, not macros, so an
 * argument with side effects is evaluated once. */
static inline int kern36_isdigit(int c)  { return (unsigned)c - '0' < 10u; }
static inline int kern36_isupper(int c)  { return (unsigned)c - 'A' < 26u; }
static inline int kern36_islower(int c)  { return (unsigned)c - 'a' < 26u; }
static inline int kern36_isalpha(int c)  { return kern36_isupper(c) || kern36_islower(c); }
static inline int kern36_isxdigit(int c) { return kern36_isdigit(c) || (unsigned)(c | 0x20) - 'a' < 6u; }
static inline int kern36_isspace(int c)  { return c == ' ' || (unsigned)c - '\t' < 5u; }
static inline int kern36_isprint(int c)  { return (unsigned)c - 0x20u < 0x5fu; }
static inline int kern36_toupper(int c)  { return kern36_islower(c) ? c - 0x20 : c; }
static inline int kern36_tolower(int c)  { return kern36_isupper(c) ? c + 0x20 : c; }
#define isdigit  kern36_isdigit
#define isupper  kern36_isupper
#define islower  kern36_islower
#define isalpha  kern36_isalpha
#define isxdigit kern36_isxdigit
#define isspace  kern36_isspace
#define isprint  kern36_isprint
#define toupper  kern36_toupper
#define tolower  kern36_tolower

#endif /* __ACKERN36_H__ */
