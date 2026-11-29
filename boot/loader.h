/* loader.h - internal interfaces of the kern36 UEFI loader (boot/). */
#ifndef K36_LOADER_H
#define K36_LOADER_H

#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include "efi.h"
#include <bootinfo.h>

#define PAGE_SIZE      4096ULL
#define ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((uint64_t)(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define PAGES(bytes)   (ALIGN_UP((uint64_t)(bytes), PAGE_SIZE) / PAGE_SIZE)

extern EFI_SYSTEM_TABLE  *g_st;
extern EFI_BOOT_SERVICES *g_bs;
extern EFI_HANDLE         g_image;

/* ---- lib.c ---- */
void  *memset(void *d, int c, size_t n);
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    guid_eq(const EFI_GUID *a, const EFI_GUID *b);

/* ---- console.c: ConOut output (only valid before ExitBootServices) ---- */
void con_init(void);
void con_color(UINTN attr);
void con_printf(const char *fmt, ...);  /* %s %c %d %u %x %p %r(EFI_STATUS), l/ll ignored */
void con_vprintf(const char *fmt, va_list ap);
const char *efi_status_str(EFI_STATUS s);
/* Prints the message in red, waits for a key press, then hands `st` back to the firmware
 * with BootServices->Exit() (the boot manager then tries the next boot option). */
__attribute__((noreturn)) void fatal(EFI_STATUS st, const char *fmt, ...);

/* ---- Post-ExitBootServices debug output: COM1 if a UART answers, else nothing. ---- */
void early_serial_init(void);
void early_serial_puts(const char *s);
void early_serial_hex(uint64_t v);

/* ---- main.c: page allocation with tracking so the final map can mark our memory ---- */
uint64_t alloc_pages(uint64_t pages, uint32_t boot_type, const char *what); /* fatal on failure */

/* ---- elf.c ---- */
struct kernel_image {
    uint64_t entry;       /* virtual */
    uint64_t virt_base;   /* page-aligned lowest PT_LOAD vaddr */
    uint64_t phys_base;   /* physical address of virt_base */
    uint64_t size;        /* page-aligned span */
    uint32_t nseg;
    struct {
        uint64_t vaddr, memsz;
        uint32_t flags; /* PF_R/PF_W/PF_X */
    } seg[16];
};
void elf_load(const uint8_t *file, uint64_t file_size, struct kernel_image *out);

/* ---- paging.c ---- */
struct cpu_features {
    int nx;          /* CPUID.80000001h:EDX[20] */
    int page1gb;     /* CPUID.80000001h:EDX[26] */
    int maxphyaddr;  /* CPUID.80000008h:EAX[7:0] */
};
void     cpu_detect(struct cpu_features *f);
uint64_t paging_pages_needed(const struct cpu_features *f, uint64_t map_top,
                             const struct kernel_image *k);
/* Builds the tables in [pool, pool + pool_pages*4K). Returns the PML4 physical address. */
uint64_t paging_build(const struct cpu_features *f, uint64_t map_top,
                      const struct kernel_image *k, uint64_t pool, uint64_t pool_pages);

/* ---- mmap.c ---- */
struct overlay { uint64_t base, length; uint32_t type; };
/* Converts the raw EFI map into `out` (capacity `cap`). Pure computation, no firmware calls:
 * runs after ExitBootServices. Returns the entry count. */
uint64_t mmap_convert(const uint8_t *efi_map, UINTN map_size, UINTN desc_size,
                      const struct overlay *ov, uint32_t n_ov,
                      struct boot_mmap_entry *out, uint64_t cap);
uint32_t efi_type_to_boot(uint32_t efi_type, uint64_t attribute);

/* ---- trampoline.S (MS ABI: rcx, rdx, r8, r9) ---- */
__attribute__((noreturn)) void boot_jump_to_kernel(uint64_t cr3, uint64_t stack_top,
                                                   uint64_t entry, uint64_t boot_info_virt);

#endif
