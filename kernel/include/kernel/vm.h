/* User address spaces: page tables + a list of virtual memory areas (VMAs). Owned by
 * PROCESS CORE (kernel/mm/vm.c). See docs/process.md, "The user address space". */
#ifndef KERNEL_VM_H
#define KERNEL_VM_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/pagewalk.h>

/* Layout of every user address space (all addresses below USER_TOP). */
#define USER_MIN_ADDR    0x10000ULL           /* nothing is ever mapped below (NULL guard) */
#define USER_STACK_TOP   0x7ffffffff000ULL    /* initial RSP is just below this */
#define USER_STACK_MAX   (8ULL << 20)         /* default RLIMIT_STACK */
#define USER_STACK_INIT  (128ULL << 10)       /* stack VMA size at exec; grows on demand */
#define USER_MMAP_TOP    (USER_STACK_TOP - (1ULL << 32)) /* mmap allocates downward from here */
#define USER_HEAP_MAX    (1ULL << 40)         /* brk may grow at most this far */
#define VM_MAX_VMAS      1024

/* Linux PROT_* values. */
#define PROT_NONE  0
#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4

/* VMA flags. */
#define VMA_ANON   0x01  /* demand-zero private memory */
#define VMA_STACK  0x02  /* the main stack: grows down on faults below it */
#define VMA_HEAP   0x04  /* the brk heap */
#define VMA_SHARED 0x08  /* MAP_SHARED|MAP_ANONYMOUS: populated at mmap, shared across fork */
#define VMA_IMAGE  0x10  /* loaded from the ELF file at exec */

/* Software PTE bit (bits 9-11 are ignored by the CPU, SDM Table 4-19): page belongs to a
 * shared mapping, so fork shares it writable instead of copy-on-write. */
#define PTE_SHARED (1ULL << 9)

struct vma {
    uint64_t start, end;        /* [start, end), page aligned */
    uint32_t prot, flags;
    struct vma *next;           /* sorted by address */
};

struct addr_space {
    uint64_t pml4;              /* physical address of the top-level table (loaded into CR3) */
    struct vma *vmas;
    int nvmas;
    uint64_t brk_start, brk;    /* heap: [brk_start, brk) */
    uint64_t stack_max;         /* RLIMIT_STACK */
    uint64_t rss_pages;         /* resident pages mapped (shared ones counted in each) */
    int users;                  /* threads using it (1 per process; as_create sets 1, the
                                 * process core counts clone(CLONE_VM) and frees at 0) */
};

/* Access types for vm_fault. */
#define VM_READ  1
#define VM_WRITE 2
#define VM_EXEC  4
/* Added to `access` by the caller only to tell the trace who touched the page (the fault
 * is resolved the same way): the program itself (#PF from ring 3), or exec writing the new
 * stack. Neither bit: the kernel inside a system call (copy_from_user ...). */
#define VM_SRC_USER 0x100
#define VM_SRC_EXEC 0x200

void vm_init(void);                        /* page refcounts, shared kernel half, kstacks */
uint64_t vm_kernel_pml4(void);
struct addr_space *as_create(void);        /* empty user half; NULL on ENOMEM */
void as_destroy(struct addr_space *as);    /* frees pages (by refcount), tables, VMAs */
struct addr_space *as_clone(struct addr_space *parent); /* fork: copy-on-write; NULL on ENOMEM */
void as_switch(struct addr_space *as);     /* load CR3 (kernel tables if as == NULL) */

/* Resolve a fault at `va` for `access` (VM_* bits): demand-zero, copy-on-write, stack
 * growth. 0 if the access may now proceed, -EFAULT (14) if it is illegal, -ENOMEM (12). */
int vm_fault(struct addr_space *as, uint64_t va, int access);

/* Add a VMA [start, start+len) (must not overlap an existing one). VMA_SHARED regions are
 * populated immediately. 0 or -errno. */
int vm_map(struct addr_space *as, uint64_t start, uint64_t len, uint32_t prot, uint32_t flags);
int vm_unmap(struct addr_space *as, uint64_t start, uint64_t len);
int vm_protect(struct addr_space *as, uint64_t start, uint64_t len, uint32_t prot);
int vm_range_free(struct addr_space *as, uint64_t start, uint64_t len); /* 1 if no VMA overlaps */
uint64_t vm_find_free(struct addr_space *as, uint64_t len); /* top-down below USER_MMAP_TOP; 0 if none */
struct vma *vm_find(struct addr_space *as, uint64_t va);
long vm_brk(struct addr_space *as, uint64_t newbrk);
int vm_discard(struct addr_space *as, uint64_t start, uint64_t len); /* MADV_DONTNEED */

/* For the ELF loader: the page at `va` (allocated and mapped with PTE flags `pte_flags` if
 * missing; if already mapped its flags are widened), returned as a kernel pointer through
 * the direct map. Works on address spaces that are not loaded in CR3. NULL on ENOMEM. */
void *vm_image_page(struct addr_space *as, uint64_t va, uint64_t pte_flags);
/* Write into any address space (faulting pages in as a write would). 0 or -errno. */
int vm_write(struct addr_space *as, uint64_t va, const void *src, size_t len);

uint64_t vm_bytes(const struct addr_space *as);   /* sum of VMA sizes */
uint64_t vm_prot_to_pte(uint32_t prot);

/* Per-process kernel stacks in their own region with an unmapped guard page below each. */
#define KSTACK_REGION   0xffffe00000000000ULL
#define KSTACK_SIZE     (32ULL << 10)
#define KSTACK_STRIDE   (64ULL << 10)
uint64_t kstack_alloc(int slot);            /* returns the top (16-aligned) or 0 */
void kstack_free(int slot);

/* Page reference counts (for copy-on-write). Pages handed to user space start at 1. */
void page_ref_inc(uint64_t phys);
int page_ref_dec(uint64_t phys);            /* returns the new count; frees the page at 0 */
int page_ref_get(uint64_t phys);

/* ---- Observability (kernel/mm/vm_trace.c, kernel/mm/vmstat.c; docs/observe-vm.md) ---- */
int vm_fault_core(struct addr_space *as, uint64_t va, int access); /* vm_fault minus the trace */
struct vm_free_stats { uint32_t freed, unshared, pt_freed; };
void as_destroy_counted(struct addr_space *as, struct vm_free_stats *st); /* as_destroy + counts */
struct vm_clone_stats { uint32_t cow, write_protected, shared, pt_pages, tlb_flush; };
extern struct vm_clone_stats vm_clone_last;  /* filled by every as_clone */
extern uint64_t vm_user_frames;   /* frames mapped by user space (reference count > 0) */
extern uint64_t vm_frames_freed;  /* user frames returned to the pmm since boot */
extern uint64_t vm_invlpg_count;  /* invlpg executed for user pages since boot */
uint64_t vm_pt_pages(const struct addr_space *as); /* page-table pages of the user half */
uint64_t vm_shared_frames(void);                   /* frames with reference count > 1 */
char *vm_kinfo_text(size_t *len);                  /* K36_KINFO_VMSTAT (kernel/mm/vmstat.c) */
char *vm_kinfo_vmas(int pid, size_t *len, long *err); /* K36_KINFO_VMAS: one process's regions */
#endif
