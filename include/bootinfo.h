/*
 * bootinfo.h - the handoff contract between the UEFI bootloader (boot/) and the kernel.
 * Shared by both; must compile freestanding with both clang (PE target) and gcc (ELF).
 *
 * STATE AT KERNEL ENTRY (kernel_entry, ELF e_entry):
 *   - Long mode, interrupts disabled (IF=0), direction flag clear.
 *   - RDI = virtual (HHDM) pointer to struct boot_info (SysV AMD64 ABI, first arg).
 *   - UEFI boot services have been exited. Runtime services are NOT remapped.
 *   - CR3 = page tables built by the bootloader:
 *       * kernel ELF PT_LOAD segments mapped at their link addresses
 *         (base 0xffffffff80000000), with per-segment permissions if possible (RWX ok).
 *       * HHDM: every physical address in [0, max(4 GiB, highest address in the
 *         memory map, framebuffer end)) mapped read/write at hhdm_offset + phys
 *         (2 MiB or 1 GiB pages allowed).
 *       * The same range is ALSO identity mapped (phys == virt) so early code and
 *         firmware pointers keep working; the kernel may drop it later.
 *   - RSP = a valid stack of at least 16 KiB (HHDM address), 16-byte aligned per ABI
 *     as if entered by CALL (i.e. (RSP + 8) % 16 == 0). The kernel switches to its own.
 *   - CR0.WP=1, CR4.PAE=1, EFER.LME/LMA=1, EFER.NXE=1. SSE state unspecified
 *     (kernel is built -mgeneral-regs-only).
 *   - GDT/IDT are whatever firmware left; the kernel installs its own immediately.
 *   - All pointers inside boot_info are HHDM virtual addresses unless named *_phys.
 *     Everything boot_info points at lives in memory marked BOOT_MEM_BOOTLOADER.
 */
#ifndef BOOTINFO_H
#define BOOTINFO_H

#include <stdint.h>

#define BOOTINFO_MAGIC   0x494236334e52454bULL /* "KERN36BI" little-endian */
#define BOOTINFO_VERSION 1

#define KERNEL_VIRT_BASE 0xffffffff80000000ULL
#define HHDM_OFFSET      0xffff800000000000ULL

enum boot_mem_type {
    BOOT_MEM_USABLE       = 1, /* free RAM */
    BOOT_MEM_RESERVED     = 2, /* never touch */
    BOOT_MEM_ACPI_RECLAIM = 3, /* ACPI tables */
    BOOT_MEM_ACPI_NVS     = 4,
    BOOT_MEM_BAD          = 5,
    BOOT_MEM_BOOTLOADER   = 6, /* boot_info, mmap, page tables, initial stack */
    BOOT_MEM_KERNEL       = 7, /* kernel image */
    BOOT_MEM_FRAMEBUFFER  = 8,
    BOOT_MEM_EFI_RUNTIME  = 9, /* EFI runtime services code/data */
    BOOT_MEM_MMIO         = 10,
};

/* Entries are sorted by base, non-overlapping, base/length page aligned (4 KiB). */
struct boot_mmap_entry {
    uint64_t base;
    uint64_t length;
    uint32_t type; /* enum boot_mem_type */
    uint32_t reserved;
};

/* Linear framebuffer from UEFI GOP. 32 bpp only (bootloader picks such a mode). */
struct boot_framebuffer {
    uint64_t phys_addr;
    uint64_t size_bytes;
    uint32_t width;  /* pixels */
    uint32_t height; /* pixels */
    uint32_t pitch;  /* BYTES per scanline */
    uint32_t bpp;    /* 32 */
    uint8_t  red_shift, red_size;
    uint8_t  green_shift, green_size;
    uint8_t  blue_shift, blue_size;
    uint8_t  reserved[2];
};

struct boot_info {
    uint64_t magic;   /* BOOTINFO_MAGIC */
    uint32_t version; /* BOOTINFO_VERSION */
    uint32_t flags;   /* reserved, 0 */

    uint64_t hhdm_offset;      /* == HHDM_OFFSET */
    uint64_t kernel_phys_base; /* lowest physical address of the loaded image */
    uint64_t kernel_virt_base; /* lowest PT_LOAD vaddr */
    uint64_t kernel_size;      /* bytes spanned, page aligned */

    uint64_t rsdp_phys;        /* ACPI RSDP (2.0 preferred), 0 if none */
    uint64_t smbios_phys;      /* SMBIOS entry point (3.0 preferred), 0 if none */
    uint64_t efi_system_table_phys;

    struct boot_framebuffer fb; /* fb.phys_addr == 0 if no framebuffer */

    uint64_t mmap_count;
    struct boot_mmap_entry *mmap; /* HHDM pointer */

    const char *cmdline;          /* HHDM pointer, NUL terminated, may be "" */
};

#endif /* BOOTINFO_H */
