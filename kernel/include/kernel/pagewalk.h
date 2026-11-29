/* x86_64 4-level page-table walk (Intel SDM Vol. 3A 4.5). Owned by PROCESS CORE.
 * The whole hardware page-table format is hidden behind these two functions so the rest of
 * the memory manager (kernel/mm/vm.c) never computes a table index itself. This file pair
 * (pagewalk.h / kernel/mm/pagewalk.c) is meant to become a student lab. */
#ifndef KERNEL_PAGEWALK_H
#define KERNEL_PAGEWALK_H
#include <stdint.h>

/* Page-table entry bits (SDM Vol. 3A Table 4-19). The same bit positions are used at every
 * level; PTE_PS only means something in a PDPT or PD entry. */
#define PTE_P     (1ULL << 0)   /* present */
#define PTE_W     (1ULL << 1)   /* writable */
#define PTE_U     (1ULL << 2)   /* user-accessible */
#define PTE_PWT   (1ULL << 3)
#define PTE_PCD   (1ULL << 4)
#define PTE_A     (1ULL << 5)   /* accessed (set by the CPU) */
#define PTE_D     (1ULL << 6)   /* dirty (set by the CPU) */
#define PTE_PS    (1ULL << 7)   /* large page */
#define PTE_G     (1ULL << 8)   /* global: survives CR3 reloads */
#define PTE_NX    (1ULL << 63)  /* no-execute (only if EFER.NXE) */
#define PTE_ADDR  0x000FFFFFFFFFF000ULL /* physical address bits 12..51 */

/* The user half of the address space: [0, USER_TOP). Everything at or above
 * 0xffff800000000000 is the shared kernel half; the gap between is non-canonical. */
#define USER_TOP  0x0000800000000000ULL

/* PTE_NX if the CPU supports (and the kernel enabled) no-execute, else 0. */
uint64_t pt_nx_bit(void);

/* Return a pointer (through the direct map) to the level-1 entry (the PTE) that maps `va`
 * in the page tables rooted at physical address `pml4`. If an intermediate table is
 * missing: with `alloc` != 0 allocate a zeroed one, otherwise return NULL. Also NULL when
 * a 2 MiB / 1 GiB page covers `va` or memory runs out. */
uint64_t *pt_walk(uint64_t pml4, uint64_t va, int alloc);

/* Map the 4 KiB page at `va` to physical `pa` with `flags` (PTE_* bits; PTE_P is implied),
 * replacing any previous mapping. Does NOT flush the TLB (the caller knows whether the
 * table is live). Returns 0, or -1 when a page table could not be allocated. */
int pt_map(uint64_t pml4, uint64_t va, uint64_t pa, uint64_t flags);
#endif
