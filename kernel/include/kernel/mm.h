/* Memory management interface. Implemented by KERNEL CORE (kernel/mm/). */
#ifndef KERNEL_MM_H
#define KERNEL_MM_H
#include <stddef.h>
#include <stdint.h>
#include <bootinfo.h>

#define PAGE_SIZE 4096ULL
#define PAGE_ALIGN_UP(x)   (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define PAGE_ALIGN_DOWN(x) ((x) & ~(PAGE_SIZE - 1))

extern uint64_t hhdm_offset; /* set by kmain before any init call */
static inline void *phys_to_virt(uint64_t phys) { return (void *)(phys + hhdm_offset); }
static inline uint64_t virt_to_phys_hhdm(const void *v) { return (uint64_t)v - hhdm_offset; }

/* Physical page allocator. Addresses are physical; 0 means out of memory. */
void pmm_init(const struct boot_info *bi);
uint64_t pmm_alloc_page(void);             /* contents undefined */
uint64_t pmm_alloc_pages(size_t count);    /* physically contiguous */
void pmm_free_page(uint64_t phys);
void pmm_free_pages(uint64_t phys, size_t count);
uint64_t pmm_total_bytes(void);
uint64_t pmm_free_bytes(void);
/* Addition (process core): physical page frames numbered below this may be allocated
 * (used to size per-page tables such as the copy-on-write reference counts). */
uint64_t pmm_page_limit(void);

/* Virtual memory. vmm_init takes over from the bootloader's page tables. */
#define VMM_WRITE   (1ULL << 1)
#define VMM_USER    (1ULL << 2)
#define VMM_NOCACHE (1ULL << 4)  /* PCD, for MMIO */
#define VMM_GLOBAL  (1ULL << 8)
#define VMM_NX      (1ULL << 63)
void vmm_init(const struct boot_info *bi);
int vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags); /* 0 ok, <0 error */
void vmm_unmap_page(uint64_t virt);
uint64_t vmm_virt_to_phys(uint64_t virt); /* 0 if unmapped */
/* Map a device region (any physical address, even above the HHDM range) uncached RW. */
void *vmm_map_mmio(uint64_t phys, size_t size);

/* --- Additions (kernel core). Virtual address space layout, see docs/core.md. --- */
#define VMM_WRITETHRU (1ULL << 3)  /* PWT; VMM_NOCACHE|VMM_WRITETHRU = strong UC (PAT 3) */
#define VMM_HHDM_BASE  HHDM_OFFSET                /* direct map of [0, vmm_hhdm_limit()) */
#define VMM_MMIO_BASE  0xffffc00000000000ULL      /* vmm_map_mmio / vmm_map_phys ranges */
#define VMM_MMIO_SIZE  (1ULL << 40)               /* 1 TiB */
#define VMM_HEAP_BASE  0xffffd00000000000ULL      /* kmalloc arena, grows upward */
#define VMM_HEAP_SIZE  (1ULL << 40)
/* Physical addresses below this are reachable through phys_to_virt(). */
uint64_t vmm_hhdm_limit(void);
/* Map [phys, phys+size) at a fresh kernel virtual range with the given VMM_* flags
 * (present is implied). Returns the virtual address corresponding to phys, NULL on error. */
void *vmm_map_phys(uint64_t phys, size_t size, uint64_t flags);

/* Kernel heap. */
void heap_init(void);
void *kmalloc(size_t size);  /* 16-byte aligned, NULL on failure */
void *kzalloc(size_t size);
void kfree(void *p);         /* NULL ok */
/* Addition (memwatch, kernel/mm/vmstat.c): bytes mapped for the heap arena, bytes free in it. */
void heap_stats(uint64_t *arena_bytes, uint64_t *free_bytes);
#endif
