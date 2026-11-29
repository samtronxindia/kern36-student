/* Lab 5 (paging): the functions you write in kernel/labs/lab5_paging.c and the helpers you
 * may call. Read docs/process.md "The user address space" and labs/lab5/handout.md.
 *
 * Vocabulary (OSTEP ch. 18-20):  VPN = virtual page number, PFN = physical frame number,
 * PTE = page-table entry. x86_64 has FOUR levels of page tables:
 *     level 4 = PML4, level 3 = PDPT (page directory pointer table),
 *     level 2 = PD (page directory), level 1 = PT (page table).
 * Each table is one 4 KiB page holding 512 eight-byte entries. */
#ifndef KERNEL_LAB5_H
#define KERNEL_LAB5_H
#include <stdint.h>
#include <kernel/pagewalk.h>   /* PTE_P, PTE_W, PTE_U, PTE_PS, PTE_NX, PTE_ADDR, USER_TOP */
#include <kernel/vm.h>         /* struct addr_space, struct vma, vm_find, PROT_*, VM_* */

/* What lab5_walk found out about one virtual address. */
struct lab5_result {
    int status;      /* LAB5_MAPPED, LAB5_NOT_PRESENT or LAB5_NOT_CANONICAL */
    int level;       /* MAPPED: level of the entry that maps the page:
                          1 = a 4 KiB page (found in a PT),
                          2 = a 2 MiB page (PS bit set in a PD entry),
                          3 = a 1 GiB page (PS bit set in a PDPT entry)
                        NOT_PRESENT: the level whose entry had P = 0 (4, 3, 2 or 1)
                        NOT_CANONICAL: 0 */
    uint64_t phys;   /* MAPPED only: the physical address that va translates to */
    int writable;    /* MAPPED only: 1 if W is set at EVERY level of the walk */
    int user;        /* MAPPED only: 1 if U is set at EVERY level of the walk */
    int executable;  /* MAPPED only: 0 if NX is set at ANY level of the walk */
};
#define LAB5_MAPPED        0
#define LAB5_NOT_PRESENT   1
#define LAB5_NOT_CANONICAL 2

/* ---- you write these (kernel/labs/lab5_paging.c) ---------------------------------- */
unsigned lab5_index(uint64_t va, int level);              /* 9-bit table index, level 4..1 */
int lab5_is_canonical(uint64_t va);                        /* bits 63..47 all equal? */
int lab5_walk(uint64_t pml4, uint64_t va, struct lab5_result *r); /* returns r->status */
int lab5_map(uint64_t pml4, uint64_t va, uint64_t pa, uint64_t flags); /* 0 or -1 */
/* stretch: the demand-zero page-fault handler, used when booted with pagefault=lab */
int lab5_page_fault(struct addr_space *as, uint64_t va, int access);

/* ---- helpers you call (kernel/labs/lab5_support.c; do not change them) ------------ */
/* Pointer to entry number `index` (0..511) of the table at PHYSICAL address table_phys.
 * The kernel cannot use a physical address directly: every physical address p is also
 * visible at the virtual address phys_to_virt(p) (the "direct map"), so this returns
 * (uint64_t *)phys_to_virt(table_phys) + index. During the tests it also checks that
 * index and table_phys make sense and reports your mistake instead of crashing. */
uint64_t *lab5_entry(uint64_t table_phys, unsigned index);
/* A new physical page to use as a page table. Like pmm_alloc_page(): contents are
 * GARBAGE (clear it with memset(phys_to_virt(p), 0, PAGE_SIZE)); returns 0 when memory is
 * exhausted. */
uint64_t lab5_alloc_table(void);
/* stretch: a new physical page for user memory (reference count 1). Contents GARBAGE. */
uint64_t lab5_alloc_user_page(void);
#endif
