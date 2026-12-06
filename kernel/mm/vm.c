/* User address spaces: page tables, VMAs, demand paging, copy-on-write, kernel stacks.
 *
 * An address space is a PML4 whose upper half (entries 256-511) points at the SAME
 * kernel PDPTs as every other address space, and whose lower half is private. vm_init()
 * pre-allocates all 256 kernel-half PDPTs once, so a kernel mapping made later (heap
 * growth, a new kernel stack, an MMIO mapping) is visible in every address space without
 * copying anything.
 *
 * The VMA list says what the process is ALLOWED to access; the page tables say what is
 * present right now. A page fault inside a VMA is resolved here (demand-zero allocation,
 * copy-on-write, stack growth); a fault outside every VMA, or one the VMA's protection
 * forbids, is a real error (SIGSEGV for user code, -EFAULT for copy_*_user).
 *
 * fork() uses copy-on-write: both processes map the same physical page read-only and each
 * page carries a reference count; the first write fault copies the page (or, when the
 * count has dropped back to 1, simply makes it writable again). */
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/trace.h>
#include <kernel/vm.h>
#include "../labs/labs_internal.h"   /* lab 5: pagefault=lab hook, demand-zero, counters */

static uint64_t kernel_pml4;
static uint16_t *refs;      /* one count per physical page frame */
static uint64_t nrefs;

/* Observability counters (kernel/mm/vm_trace.c, memwatch, docs/observe-vm.md). Each is
 * one increment where the kernel already does the work, whether tracing is on or not. */
uint64_t vm_user_frames;    /* frames with a reference count > 0 (mapped by user space) */
uint64_t vm_frames_freed;   /* user frames whose count dropped to 0 (back to the pmm) */
uint64_t vm_invlpg_count;   /* invlpg executed for user pages */
struct vm_clone_stats vm_clone_last;  /* what the last as_clone did */

/* ---- page reference counts ------------------------------------------------------- */

void page_ref_inc(uint64_t phys) {
    uint64_t i = phys / PAGE_SIZE;
    KASSERT(i < nrefs && refs[i] < 0xFFFF);
    if (refs[i]++ == 0) vm_user_frames++;
}

int page_ref_dec(uint64_t phys) {
    uint64_t i = phys / PAGE_SIZE;
    KASSERT(i < nrefs);
    if (refs[i] == 0) panic("vm: page %lx reference count underflow", phys);
    if (--refs[i] == 0) {
        pmm_free_page(phys);
        vm_user_frames--;
        vm_frames_freed++;
    }
    return refs[i];
}

int page_ref_get(uint64_t phys) { return refs[phys / PAGE_SIZE]; }

/* Frames mapped by more than one address space (copy-on-write or MAP_SHARED). */
uint64_t vm_shared_frames(void) {
    uint64_t n = 0;
    for (uint64_t i = 0; i < nrefs; i++) n += refs[i] > 1;
    return n;
}

/* A fresh zeroed user page with reference count 1, or 0. */
static uint64_t user_page_alloc(void) {
    uint64_t p = pmm_alloc_page();
    if (!p) return 0;
    memset(phys_to_virt(p), 0, PAGE_SIZE);
    refs[p / PAGE_SIZE] = 1;
    vm_user_frames++;
    return p;
}

void vm_init(void) {
    kernel_pml4 = read_cr3() & PTE_ADDR;
    nrefs = pmm_page_limit();
    uint64_t pages = PAGE_ALIGN_UP(nrefs * sizeof *refs) / PAGE_SIZE;
    uint64_t p = pmm_alloc_pages(pages);
    if (!p) panic("vm: no memory for %lu page reference counts", nrefs);
    refs = phys_to_virt(p);
    memset(refs, 0, pages * PAGE_SIZE);

    /* Share the kernel half: make sure every PML4 entry 256..511 points at a table now, so
     * as_create() can copy them and later kernel mappings appear everywhere. */
    uint64_t *pml4 = phys_to_virt(kernel_pml4);
    int added = 0;
    for (int i = 256; i < 512; i++) {
        if (pml4[i] & PTE_P) continue;
        uint64_t t = pmm_alloc_page();
        if (!t) panic("vm: no memory for kernel PDPTs");
        memset(phys_to_virt(t), 0, PAGE_SIZE);
        pml4[i] = t | PTE_P | PTE_W;
        added++;
    }
    /* Kernel-mode writes to read-only pages must fault (copy-on-write correctness). */
    __asm__ volatile("mov %%cr0, %%rax; or $0x10000, %%rax; mov %%rax, %%cr0" ::: "rax", "memory");
    kprintf("vm: %lu KiB of page refcounts, %d kernel-half PDPTs pre-allocated, NX %s\n",
            pages * 4, added, pt_nx_bit() ? "on" : "off");
}

uint64_t vm_kernel_pml4(void) { return kernel_pml4; }

static int is_live(const struct addr_space *as) { return (read_cr3() & PTE_ADDR) == as->pml4; }
/* TLB shootdown, and why there is none: a changed or removed PTE must leave every TLB
 * that may cache it. With several threads in one address space a multi-processor kernel
 * would have to interrupt every CPU running one of them (an IPI) and wait. kern36 has ONE
 * CPU, hence one TLB: if the address space is loaded, the thread changing it is the one on
 * the CPU and invlpg here is enough; the other threads are not running, and when one of
 * them is switched in, sched_switch keeps the same CR3 (as_switch) and finds the TLB
 * already clean. If it is not loaded, its entries were flushed by the CR3 load that took
 * it off the CPU. The same holds for copy-on-write breaks and munmap/mprotect. */
static void flush(const struct addr_space *as, uint64_t va) {
    if (is_live(as)) { invlpg(va); vm_invlpg_count++; }
}

uint64_t vm_prot_to_pte(uint32_t prot) {
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC)))
        return PTE_NX;                  /* PROT_NONE: present but supervisor-only */
    uint64_t f = PTE_U;
    if (prot & PROT_WRITE) f |= PTE_W;
    if (!(prot & PROT_EXEC)) f |= PTE_NX;
    return f;
}

/* ---- address spaces --------------------------------------------------------------- */

struct addr_space *as_create(void) {
    struct addr_space *as = kzalloc(sizeof *as);
    if (!as) return NULL;
    uint64_t p = pmm_alloc_page();
    if (!p) { kfree(as); return NULL; }
    uint64_t *n = phys_to_virt(p), *k = phys_to_virt(kernel_pml4);
    memset(n, 0, PAGE_SIZE / 2);
    memcpy(n + 256, k + 256, PAGE_SIZE / 2);
    as->pml4 = p;
    as->stack_max = USER_STACK_MAX;
    as->users = 1;
    return as;
}

/* Free the user part of a page-table tree: level 4 = PML4 (only entries 0..255). The
 * counts in *st are what the trace reports (vm_trace.c); collecting them costs nothing. */
static void free_level(uint64_t table, int level, struct vm_free_stats *st) {
    uint64_t *t = phys_to_virt(table);
    int n = level == 4 ? 256 : 512;
    for (int i = 0; i < n; i++) {
        if (!(t[i] & PTE_P)) continue;
        if (level == 1) {
            if (page_ref_dec(t[i] & PTE_ADDR) == 0) st->freed++;
            else st->unshared++;
        } else {
            free_level(t[i] & PTE_ADDR, level - 1, st);
        }
    }
    pmm_free_page(table);
    st->pt_freed++;
}

void as_destroy_counted(struct addr_space *as, struct vm_free_stats *st) {
    memset(st, 0, sizeof *st);
    if (!as) return;
    if (is_live(as)) write_cr3(kernel_pml4);
    free_level(as->pml4, 4, st);
    while (as->vmas) { struct vma *v = as->vmas; as->vmas = v->next; kfree(v); }
    kfree(as);
}

void as_destroy(struct addr_space *as) {
    struct vm_free_stats st;
    as_destroy_counted(as, &st);
}

/* Page-table pages of the user half (the PML4 included): counted, not stored. */
static uint64_t count_level(uint64_t table, int level) {
    uint64_t *t = phys_to_virt(table), n = 1;
    if (level == 1) return 1;
    for (int i = 0; i < (level == 4 ? 256 : 512); i++)
        if (t[i] & PTE_P) n += count_level(t[i] & PTE_ADDR, level - 1);
    return n;
}

uint64_t vm_pt_pages(const struct addr_space *as) { return as ? count_level(as->pml4, 4) : 0; }

void as_switch(struct addr_space *as) {
    uint64_t want = as ? as->pml4 : kernel_pml4;
    if ((read_cr3() & PTE_ADDR) != want) write_cr3(want);
}

/* fork: copy the tree. Private writable pages become read-only in BOTH trees and gain a
 * reference; the first write by either side faults into vm_fault's copy-on-write path. */
static int copy_level(uint64_t *src, uint64_t *dst, int level, uint64_t *rss,
                      struct vm_clone_stats *st) {
    int n = level == 4 ? 256 : 512;
    for (int i = 0; i < n; i++) {
        uint64_t e = src[i];
        if (!(e & PTE_P)) continue;
        if (level == 1) {
            if (e & PTE_SHARED) st->shared++;
            else st->cow++;
            if (!(e & PTE_SHARED) && (e & PTE_W)) { e &= ~PTE_W; src[i] = e; st->write_protected++; }
            dst[i] = e;
            page_ref_inc(e & PTE_ADDR);
            (*rss)++;
        } else {
            uint64_t t = pmm_alloc_page();
            if (!t) return -1;
            st->pt_pages++;
            memset(phys_to_virt(t), 0, PAGE_SIZE);
            dst[i] = t | (e & (PTE_P | PTE_W | PTE_U));
            if (copy_level(phys_to_virt(e & PTE_ADDR), phys_to_virt(t), level - 1, rss, st) < 0) return -1;
        }
    }
    return 0;
}

struct addr_space *as_clone(struct addr_space *parent) {
    struct addr_space *as = as_create();
    if (!as) return NULL;
    as->brk_start = parent->brk_start;
    as->brk = parent->brk;
    as->stack_max = parent->stack_max;
    struct vma **tail = &as->vmas;
    for (struct vma *v = parent->vmas; v; v = v->next) {
        struct vma *c = kmalloc(sizeof *c);
        if (!c) { as_destroy(as); return NULL; }
        *c = *v;
        c->next = NULL;
        *tail = c; tail = &c->next;
        as->nvmas++;
    }
    memset(&vm_clone_last, 0, sizeof vm_clone_last);
    vm_clone_last.pt_pages = 1;                     /* the child's PML4 */
    int r = copy_level(phys_to_virt(parent->pml4), phys_to_virt(as->pml4), 4, &as->rss_pages,
                       &vm_clone_last);
    /* The parent's PTEs lost their W bits: stale writable TLB entries must go. */
    if (is_live(parent)) { write_cr3(parent->pml4); vm_clone_last.tlb_flush = 1; }
    if (r < 0) { as_destroy(as); return NULL; }
    return as;
}

/* ---- VMAs ------------------------------------------------------------------------- */

struct vma *vm_find(struct addr_space *as, uint64_t va) {
    for (struct vma *v = as->vmas; v && v->start <= va; v = v->next)
        if (va < v->end) return v;
    return NULL;
}

int vm_range_free(struct addr_space *as, uint64_t start, uint64_t len) {
    uint64_t end = start + len;
    if (end < start) return 0;
    for (struct vma *v = as->vmas; v; v = v->next)
        if (v->start < end && start < v->end) return 0;
    return 1;
}

static void vma_insert(struct addr_space *as, struct vma *n) {
    struct vma **pp = &as->vmas;
    while (*pp && (*pp)->start < n->start) pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
    as->nvmas++;
}

/* Make sure no VMA straddles `addr`. */
static int vma_split(struct addr_space *as, uint64_t addr) {
    struct vma *v = vm_find(as, addr);
    if (!v || v->start == addr) return 0;
    if (as->nvmas >= VM_MAX_VMAS) return -ENOMEM;
    struct vma *n = kmalloc(sizeof *n);
    if (!n) return -ENOMEM;
    *n = *v;
    n->start = addr;
    v->end = addr;
    v->next = n;
    as->nvmas++;
    return 0;
}

static int range_ok(uint64_t start, uint64_t len) {
    return !(start & (PAGE_SIZE - 1)) && len && start >= USER_MIN_ADDR &&
           start + len > start && start + len <= USER_TOP;
}

/* Remove the page mappings in [start, end) (VMAs untouched). */
static void unmap_pages(struct addr_space *as, uint64_t start, uint64_t end) {
    for (uint64_t va = start; va < end && va >= start; ) {
        uint64_t *pte = pt_walk(as->pml4, va, 0);
        if (!pte) { va = (va + (1ULL << 21)) & ~((1ULL << 21) - 1); continue; } /* no PT here */
        if (*pte & PTE_P) {
            page_ref_dec(*pte & PTE_ADDR);
            *pte = 0;
            flush(as, va);
            as->rss_pages--;
        }
        va += PAGE_SIZE;
    }
}

int vm_map(struct addr_space *as, uint64_t start, uint64_t len, uint32_t prot, uint32_t flags) {
    len = PAGE_ALIGN_UP(len);
    if (!range_ok(start, len)) return -EINVAL;
    if (!vm_range_free(as, start, len)) return -EEXIST;
    if (as->nvmas >= VM_MAX_VMAS) return -ENOMEM;
    struct vma *v = kmalloc(sizeof *v);
    if (!v) return -ENOMEM;
    v->start = start; v->end = start + len; v->prot = prot; v->flags = flags;
    vma_insert(as, v);
    if (flags & VMA_SHARED) {
        /* Populate now so that fork shares the very same pages (no shared page cache). */
        for (uint64_t va = start; va < start + len; va += PAGE_SIZE) {
            uint64_t p = user_page_alloc();
            if (!p || pt_map(as->pml4, va, p, vm_prot_to_pte(prot) | PTE_SHARED) < 0) {
                if (p) page_ref_dec(p);
                vm_unmap(as, start, len);
                return -ENOMEM;
            }
            as->rss_pages++;
            flush(as, va);
        }
    }
    return 0;
}

int vm_unmap(struct addr_space *as, uint64_t start, uint64_t len) {
    len = PAGE_ALIGN_UP(len);
    if ((start & (PAGE_SIZE - 1)) || !len || start + len < start || start + len > USER_TOP)
        return -EINVAL;
    uint64_t end = start + len;
    if (vma_split(as, start) < 0 || vma_split(as, end) < 0) return -ENOMEM;
    struct vma **pp = &as->vmas;
    while (*pp) {
        struct vma *v = *pp;
        if (v->start >= start && v->end <= end) {
            unmap_pages(as, v->start, v->end);
            *pp = v->next;
            kfree(v);
            as->nvmas--;
        } else {
            pp = &v->next;
        }
    }
    return 0;
}

int vm_protect(struct addr_space *as, uint64_t start, uint64_t len, uint32_t prot) {
    len = PAGE_ALIGN_UP(len);
    if ((start & (PAGE_SIZE - 1)) || start + len < start || start + len > USER_TOP) return -EINVAL;
    if (!len) return 0;
    uint64_t end = start + len;
    /* Linux: -ENOMEM if any part of the range is unmapped. */
    uint64_t at = start;
    for (struct vma *v = as->vmas; v && at < end; v = v->next) {
        if (v->end <= at) continue;
        if (v->start > at) return -ENOMEM;
        at = v->end;
    }
    if (at < end) return -ENOMEM;
    if (vma_split(as, start) < 0 || vma_split(as, end) < 0) return -ENOMEM;
    for (struct vma *v = as->vmas; v; v = v->next)
        if (v->start >= start && v->end <= end) v->prot = prot;
    for (uint64_t va = start; va < end; ) {
        uint64_t *pte = pt_walk(as->pml4, va, 0);
        if (!pte) { va = (va + (1ULL << 21)) & ~((1ULL << 21) - 1); continue; }
        if (*pte & PTE_P) {
            uint64_t pa = *pte & PTE_ADDR, sh = *pte & PTE_SHARED;
            uint64_t f = vm_prot_to_pte(prot) | sh;
            /* A page still shared copy-on-write must stay read-only. */
            if ((f & PTE_W) && !sh && page_ref_get(pa) > 1) f &= ~PTE_W;
            *pte = pa | PTE_P | (f & (~PTE_NX | pt_nx_bit()));
            flush(as, va);
        }
        va += PAGE_SIZE;
    }
    return 0;
}

uint64_t vm_find_free(struct addr_space *as, uint64_t len) {
    len = PAGE_ALIGN_UP(len);
    uint64_t floor = as->brk_start + USER_HEAP_MAX;  /* leave room for the heap to grow */
    if (floor < USER_MIN_ADDR) floor = USER_MIN_ADDR;
    uint64_t best = 0, prev_end = floor;
    for (struct vma *v = as->vmas; ; v = v->next) {
        uint64_t gap_end = v ? v->start : USER_MMAP_TOP;
        if (gap_end > USER_MMAP_TOP) gap_end = USER_MMAP_TOP;
        if (gap_end > prev_end && gap_end - prev_end >= len) best = gap_end - len;
        if (!v) break;
        if (v->end > prev_end) prev_end = v->end;
    }
    return best;
}

long vm_brk(struct addr_space *as, uint64_t newbrk) {
    if (newbrk < as->brk_start || newbrk > as->brk_start + USER_HEAP_MAX) return (long)as->brk;
    uint64_t old_end = PAGE_ALIGN_UP(as->brk), new_end = PAGE_ALIGN_UP(newbrk);
    if (new_end > old_end) {
        if (!vm_range_free(as, old_end, new_end - old_end)) return (long)as->brk;
        if (new_end - old_end > pmm_free_bytes()) return (long)as->brk; /* no overcommit beyond RAM */
        struct vma *h = old_end > as->brk_start ? vm_find(as, old_end - 1) : NULL;
        if (h && (h->flags & VMA_HEAP) && h->end == old_end) h->end = new_end;
        else if (vm_map(as, old_end, new_end - old_end, PROT_READ | PROT_WRITE, VMA_ANON | VMA_HEAP) < 0)
            return (long)as->brk;
    } else if (new_end < old_end) {
        vm_unmap(as, new_end, old_end - new_end);
    }
    as->brk = newbrk;
    return (long)newbrk;
}

/* MADV_DONTNEED on private anonymous memory: drop the pages; the next touch gets zeroes. */
int vm_discard(struct addr_space *as, uint64_t start, uint64_t len) {
    uint64_t end = start + PAGE_ALIGN_UP(len);
    for (struct vma *v = as->vmas; v; v = v->next) {
        if (v->end <= start || v->start >= end || (v->flags & VMA_SHARED)) continue;
        if (!(v->flags & (VMA_ANON | VMA_STACK | VMA_HEAP))) continue;
        unmap_pages(as, v->start > start ? v->start : start, v->end < end ? v->end : end);
    }
    return 0;
}

uint64_t vm_bytes(const struct addr_space *as) {
    uint64_t n = 0;
    for (const struct vma *v = as->vmas; v; v = v->next) n += v->end - v->start;
    return n;
}

/* ---- faults ----------------------------------------------------------------------- */

/* Counters reported by k36_vmstat (system call 1103, used by the lab 5 tests). */
struct k36_vmstat vm_stats;

/* Stack growth: a fault just below the stack VMA, within RLIMIT_STACK, and never closer
 * than one guard page to the mapping below, extends the stack VMA down to the faulting page.
 * Returns the stack VMA, or NULL if va is not a legal stack-growth address. */
static struct vma *stack_grow(struct addr_space *as, uint64_t va) {
    uint64_t page = PAGE_ALIGN_DOWN(va);
    struct vma *prev = NULL, *s = as->vmas;
    while (s && s->end <= va) { prev = s; s = s->next; }
    if (!s || !(s->flags & VMA_STACK) || s->end - page > as->stack_max) return NULL;
    if (prev && prev->end + PAGE_SIZE > page) return NULL;
    s->start = page;
    vm_stats.stack_growth++;
    return s;
}

/* The fault itself (vm_fault below adds the trace). access: VM_READ/WRITE/EXEC only. */
int vm_fault_core(struct addr_space *as, uint64_t va, int access) {
    if (!as || va >= USER_TOP) return -EFAULT;
    vm_stats.faults++;
    uint64_t page = PAGE_ALIGN_DOWN(va);
    struct vma *v = vm_find(as, va);
    if (!v) v = stack_grow(as, va);         /* NULL: va is outside every region */

    /* Lab 5 stretch: booted with pagefault=lab, the student's lab5_page_fault() handles every
     * fault on a page that is not present (kernel/labs/lab5_paging.c). Copy-on-write (present
     * pages) and stack growth (above) stay here. */
    if (lab5_pf_mode) {
        uint64_t *cur = pt_walk(as->pml4, page, 0);
        if (!cur || !(*cur & PTE_P)) {
            vm_stats.lab_calls++;
            int r = lab5_page_fault(as, va, access);
            if (r == 0) vm_stats.lab_ok++;
            int valid = v && !((access & VM_WRITE) && !(v->prot & PROT_WRITE)) &&
                        !((access & VM_EXEC) && !(v->prot & PROT_EXEC)) &&
                        (v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
            if (r == 0 || vm_stats.lab_ok != 0 || !valid) return r;
            /* The student's handler refused a valid access (inside a region, permissions
             * fine) before it ever handled a single fault: init cannot even start, and the
             * boot would only hang. The starter code does exactly this. Say so once (the
             * lab 5 grader looks for "refused a valid page fault") and use the kernel's own
             * handler from now on. */
            kprintf("lab5: pagefault=lab: your lab5_page_fault() refused a valid page fault before handling "
                    "any (va 0x%lx, inside a mapped region; it returned %d), so no program could run "
                    "(the starter code does this). The kernel's own handler is used from now on.\n", va, r);
            lab5_pf_mode = 0;
            vm_stats.lab_mode = 0;
        }
    }

    if (!v) return -EFAULT;
    if ((access & VM_WRITE) && !(v->prot & PROT_WRITE)) return -EFAULT;
    if ((access & VM_EXEC) && !(v->prot & PROT_EXEC)) return -EFAULT;
    if (!(v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return -EFAULT;

    uint64_t *pte = pt_walk(as->pml4, page, 1);
    if (!pte) return -ENOMEM;
    uint64_t want = vm_prot_to_pte(v->prot) & (~PTE_NX | pt_nx_bit());
    if (!(*pte & PTE_P)) {
        /* Demand-zero: first touch of anonymous memory (heap, stack, mmap, bss tail).
         * Allocate a page, zero it, map it (kernel/labs/lab5_ref.c: this is the lab 5
         * stretch exercise, so the code ships prebuilt in the student tree). */
        return lab5_ref_demand_zero(as, page, want);
    }
    if ((access & VM_WRITE) && !(*pte & PTE_W)) {
        uint64_t old = *pte & PTE_ADDR;
        vm_stats.cow++;
        if ((*pte & PTE_SHARED) || page_ref_get(old) == 1) {
            *pte |= PTE_W;              /* last owner of a COW page: just reclaim it */
        } else {
            uint64_t p = pmm_alloc_page();
            if (!p) return -ENOMEM;
            memcpy(phys_to_virt(p), phys_to_virt(old), PAGE_SIZE);
            refs[p / PAGE_SIZE] = 1;
            vm_user_frames++;
            *pte = p | PTE_P | want;
            page_ref_dec(old);
        }
        flush(as, page);
        return 0;
    }
    /* Present and allowed: a stale TLB entry (e.g. after mprotect in another path). */
    flush(as, page);
    return 0;
}

/* Tracing off: one test of trace_on. On: kernel/mm/vm_trace.c records what happened (it
 * calls vm_fault_core). The VM_SRC_* bits only tell the trace who touched the page. */
int vm_fault(struct addr_space *as, uint64_t va, int access) {
    if (__builtin_expect(trace_on, 0)) return trace_vm_fault(as, va, access);
    return vm_fault_core(as, va, access & (VM_READ | VM_WRITE | VM_EXEC));
}

/* ---- helpers for exec ------------------------------------------------------------- */

void *vm_image_page(struct addr_space *as, uint64_t va, uint64_t pte_flags) {
    uint64_t *pte = pt_walk(as->pml4, PAGE_ALIGN_DOWN(va), 1);
    if (!pte) return NULL;
    pte_flags &= ~PTE_NX | pt_nx_bit();
    if (*pte & PTE_P) {
        /* Two segments share this page: the union of their permissions. */
        *pte |= pte_flags & (PTE_W | PTE_U);
        if (!(pte_flags & PTE_NX)) *pte &= ~PTE_NX;
    } else {
        uint64_t p = user_page_alloc();
        if (!p) return NULL;
        *pte = p | PTE_P | (pte_flags & ~PTE_ADDR);
        as->rss_pages++;
    }
    flush(as, PAGE_ALIGN_DOWN(va));
    return phys_to_virt(*pte & PTE_ADDR);
}

int vm_write(struct addr_space *as, uint64_t va, const void *src, size_t len) {
    const uint8_t *s = src;
    while (len) {
        int r = vm_fault(as, va, VM_WRITE | VM_SRC_EXEC);
        if (r < 0) return r;
        uint64_t *pte = pt_walk(as->pml4, va, 0);
        if (!pte || !(*pte & PTE_P)) return -EFAULT;
        size_t off = va & (PAGE_SIZE - 1), n = PAGE_SIZE - off;
        if (n > len) n = len;
        memcpy((uint8_t *)phys_to_virt(*pte & PTE_ADDR) + off, s, n);
        s += n; va += n; len -= n;
    }
    return 0;
}

/* ---- kernel stacks ---------------------------------------------------------------- */

uint64_t kstack_alloc(int slot) {
    uint64_t top = KSTACK_REGION + (uint64_t)(slot + 1) * KSTACK_STRIDE;
    for (uint64_t va = top - KSTACK_SIZE; va < top; va += PAGE_SIZE) {
        uint64_t p = pmm_alloc_page();
        /* Clear the page: no stale data from its previous user can leak through
         * uninitialised kernel locals, and under QEMU without KVM it matters for speed. A
         * recycled page that once held a program's code keeps QEMU's translations of that
         * code alive as long as the bytes are not overwritten; while it has any, EVERY
         * store into the page takes QEMU's slow self-modifying-code check. As the top page
         * of a kernel stack (each system call pushes its frame there) that made system
         * calls about 30 times slower in some processes. Writing the whole page once ends
         * it (found with QEMU's memory_notdirty_write_access trace; docs/tracing.md 7). */
        if (p) memset(phys_to_virt(p), 0, PAGE_SIZE);
        if (!p || pt_map(kernel_pml4, va, p, PTE_W | PTE_G | PTE_NX) < 0) {
            if (p) pmm_free_page(p);
            for (uint64_t u = top - KSTACK_SIZE; u < va; u += PAGE_SIZE) {
                uint64_t *pte = pt_walk(kernel_pml4, u, 0);
                pmm_free_page(*pte & PTE_ADDR);
                *pte = 0;
                invlpg(u);
            }
            return 0;
        }
        invlpg(va);
    }
    return top;
}

void kstack_free(int slot) {
    uint64_t top = KSTACK_REGION + (uint64_t)(slot + 1) * KSTACK_STRIDE;
    for (uint64_t va = top - KSTACK_SIZE; va < top; va += PAGE_SIZE) {
        uint64_t *pte = pt_walk(kernel_pml4, va, 0);
        if (!pte || !(*pte & PTE_P)) continue;
        pmm_free_page(*pte & PTE_ADDR);
        *pte = 0;
        invlpg(va);
    }
}
