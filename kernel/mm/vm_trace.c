/* Virtual memory made visible: the trace events of kinds 32-41 (user/include/k36_trace.h).
 *
 * The other files call in here only while a tracing session runs (one test of trace_on at
 * each call site, see <kernel/trace.h>), so none of this costs anything otherwise. Nothing
 * here decides anything about memory: the fault is resolved by vm_fault_core (vm.c), the
 * address space is changed by vm.c and sys_mm.c; this file looks at the state before and
 * after and writes down what changed:
 *
 *   VM_FAULT   which address, what kind of access, which region, what the kernel did
 *              (demand-zero page, copy-on-write copy, stack growth, SIGSEGV), which frame
 *   VM_WALK    the translation of that address afterwards, as the kernel's REFERENCE walk
 *              (lab5_ref_translate, the one behind the vtop command) reports it
 *   VM_MAP     mmap, munmap, mprotect, brk, madvise
 *   VM_REGION  the regions (VMAs) of an address space: after exec, when a process
 *              becomes traced
 *   VM_FORK, VM_EXEC, VM_RELEASE, VM_PTALLOC, VM_TLB, VM_FRAMES
 *
 * Context: process context only (page faults from user mode and from copy_*_user, system
 * calls, fork, exec, exit). A fault is resolved with interrupts off while it is traced, so
 * the free-frame count before and after tells exactly how many page-table pages it took;
 * vm_fault_core never sleeps, so that is allowed. */
#define K36_TRACE_KERNEL
#include "../../user/include/k36_trace.h"
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/trace.h>
#include <kernel/vm.h>
#include "../labs/labs_internal.h"   /* vm_stats; lab5_ref_translate (prebuilt reference) */

_Static_assert(K36TR_VM_READ == VM_READ && K36TR_VM_WRITE == VM_WRITE && K36TR_VM_EXEC == VM_EXEC,
               "access bits");
_Static_assert(K36TR_REL_EXIT == TRACE_VM_REL_EXIT && K36TR_REL_EXEC == TRACE_VM_REL_EXEC, "why");

#define M_VM K36TR_M_VM
#define M_ALLOC K36TR_M_ALLOC

static uint32_t free_frames(void) { return (uint32_t)(pmm_free_bytes() / PAGE_SIZE); }

static int wants(uint32_t mask, const struct proc *p) { return trace_event_wanted(mask, p); }

static uint8_t region_of(const struct vma *v) {
    if (!v) return K36TR_RGN_NONE;
    if (v->flags & VMA_STACK) return K36TR_RGN_STACK;
    if (v->flags & VMA_HEAP) return K36TR_RGN_HEAP;
    if (v->flags & VMA_SHARED) return K36TR_RGN_SHARED;
    if (v->flags & VMA_IMAGE) return (v->prot & PROT_EXEC) ? K36TR_RGN_CODE : K36TR_RGN_DATA;
    return K36TR_RGN_MMAP;
}

/* The page-table entry of a page, or 0 (pt_walk without allocating: vm.c's own lookup). */
static uint64_t pte_of(struct addr_space *as, uint64_t page) {
    if (page >= USER_TOP) return 0;
    uint64_t *pte = pt_walk(as->pml4, page, 0);
    return pte && (*pte & PTE_P) ? *pte : 0;
}

/* Pages of [start, end) present in the page tables (skips 2 MiB at a time where there is
 * no page table at all, as unmap_pages in vm.c does). */
static uint32_t count_present(struct addr_space *as, uint64_t start, uint64_t end) {
    uint32_t n = 0;
    for (uint64_t va = start; va < end && va >= start; ) {
        uint64_t *pte = pt_walk(as->pml4, va, 0);
        if (!pte) { va = (va + (1ULL << 21)) & ~((1ULL << 21) - 1); continue; }
        if (*pte & PTE_P) n++;
        va += PAGE_SIZE;
    }
    return n;
}

static void frames_event(struct proc *p, int why, uint32_t allocated, uint32_t freed,
                         uint32_t pt_allocated, uint32_t unshared, uint64_t frame) {
    if (!wants(M_ALLOC, p) || !(allocated || freed || unshared)) return;
    struct k36_trace_event e;
    trace_event_init(&e, K36TR_EV_VM_FRAMES, p, 0);
    struct k36tr_vm_frames *f = &e.u.vm_frames;
    f->allocated = allocated;
    f->freed = freed;
    f->pt_allocated = pt_allocated;
    f->unshared = unshared;
    f->free_frames = free_frames();
    f->total_frames = (uint32_t)(pmm_total_bytes() / PAGE_SIZE);
    f->user_frames = (uint32_t)vm_user_frames;
    f->why = (uint8_t)why;
    f->frame = frame;
    trace_event_emit(&e);
}

static void tlb_event(struct proc *p, int kind, int why, uint64_t addr, uint64_t len,
                      uint32_t pages, uint64_t cr3) {
    if (!wants(M_VM, p)) return;
    struct k36_trace_event e;
    trace_event_init(&e, K36TR_EV_VM_TLB, p, 0);
    e.u.vm_tlb.addr = addr;
    e.u.vm_tlb.len = len;
    e.u.vm_tlb.pages = pages;
    e.u.vm_tlb.kind = (uint8_t)kind;
    e.u.vm_tlb.why = (uint8_t)why;
    e.u.vm_tlb.cr3 = cr3;
    trace_event_emit(&e);
}

/* ---- page faults -------------------------------------------------------------------- */

static void walk_event(struct proc *p, struct addr_space *as, uint64_t va) {
    struct k36_vtop t;
    lab5_ref_translate(as->pml4, va, NULL, &t);
    struct k36_trace_event e;
    trace_event_init(&e, K36TR_EV_VM_WALK, p, 0);
    struct k36tr_vm_walk *w = &e.u.vm_walk;
    w->addr = va;
    w->phys = t.phys;
    w->status = t.status;
    w->level = (int8_t)t.level;
    w->nlevels = (uint8_t)(t.nlevels > 4 ? 4 : t.nlevels);
    w->perm = (uint8_t)((t.writable ? 1 : 0) | (t.user ? 2 : 0) | (t.executable ? 4 : 0));
    for (int i = 0; i < w->nlevels; i++) {
        w->table_pfn[i] = (uint32_t)(t.lv[i].table >> 12);
        w->index[i] = (uint16_t)t.lv[i].index;
        w->entry[i] = t.lv[i].entry;
    }
    w->page_size = t.page_size;
    trace_event_emit(&e);
}

int trace_vm_fault(struct addr_space *as, uint64_t va, int access) {
    int src = (access & VM_SRC_USER) ? K36TR_VMSRC_USER
            : (access & VM_SRC_EXEC) ? K36TR_VMSRC_EXEC : K36TR_VMSRC_KERNEL;
    access &= VM_READ | VM_WRITE | VM_EXEC;
    struct proc *p = cur_proc;
    /* exec writing a new program's stack is not shown: the EXEC event summarizes it. */
    if (!as || src == K36TR_VMSRC_EXEC || !wants(M_VM | M_ALLOC, p))
        return vm_fault_core(as, va, access);

    uint64_t page = PAGE_ALIGN_DOWN(va);
    uint64_t fl = irq_save();
    uint64_t old = pte_of(as, page);
    uint16_t old_refs = old ? (uint16_t)page_ref_get(old & PTE_ADDR) : 0;
    struct k36_vmstat s0 = vm_stats;
    uint32_t free0 = free_frames();
    uint64_t inv0 = vm_invlpg_count;
    int r = vm_fault_core(as, va, access);
    uint64_t now = pte_of(as, page);
    uint32_t free1 = free_frames();
    irq_restore(fl);

    struct vma *v = va < USER_TOP ? vm_find(as, va) : NULL;
    uint8_t outcome;
    int data_pages = 0;
    if (s0.lab_ok != vm_stats.lab_ok) { outcome = K36TR_PF_LAB; data_pages = 1; }
    else if (s0.lab_calls != vm_stats.lab_calls && r < 0) outcome = K36TR_PF_LAB_REFUSED;
    else if (r == -ENOMEM) outcome = K36TR_PF_OOM;
    else if (r < 0) outcome = v ? K36TR_PF_SEGV_PROT : K36TR_PF_SEGV_UNMAPPED;
    else if (s0.demand_zero != vm_stats.demand_zero) { outcome = K36TR_PF_DEMAND_ZERO; data_pages = 1; }
    else if (s0.cow != vm_stats.cow) {
        outcome = (now & PTE_ADDR) != (old & PTE_ADDR) ? K36TR_PF_COW_COPY : K36TR_PF_COW_REUSE;
        data_pages = outcome == K36TR_PF_COW_COPY;
    } else outcome = K36TR_PF_SPURIOUS;
    int allocated = free0 > free1 ? (int)(free0 - free1) : 0;
    int pt_new = allocated - data_pages;
    if (pt_new < 0) pt_new = 0;
    if (pt_new > 3) pt_new = 3;

    if (wants(M_VM, p)) {
        struct k36_trace_event e;
        trace_event_init(&e, K36TR_EV_VM_FAULT, p, src == K36TR_VMSRC_USER ? 3 : 0);
        struct k36tr_vm_fault *f = &e.u.vm_fault;
        f->addr = va;
        f->rip = src == K36TR_VMSRC_USER ? p->fault_rip : 0;
        f->frame = now & PTE_ADDR;
        f->old_frame = outcome == K36TR_PF_COW_COPY || outcome == K36TR_PF_COW_REUSE ? old & PTE_ADDR : 0;
        if (v) {
            f->vma_start = v->start;
            f->vma_end = v->end;
            f->vma_prot = v->prot;
        } else {
            /* The gap around the address: the end of the region below, the start of the
             * region above. */
            f->vma_end = USER_TOP;
            if (va < USER_TOP)
                for (struct vma *w = as->vmas; w; w = w->next) {
                    if (w->end <= va) f->vma_start = w->end;
                    else { f->vma_end = w->start; break; }
                }
        }
        f->rss = (uint32_t)as->rss_pages;
        f->free_frames = free1;
        f->old_refs = f->old_frame ? old_refs : 0;
        f->access = (uint8_t)access;
        f->source = (uint8_t)src;
        f->region = region_of(v);
        f->outcome = outcome;
        if (s0.stack_growth != vm_stats.stack_growth) f->flags |= K36TR_PFF_STACK_GREW;
        if (vm_invlpg_count != inv0 || (r == 0 && outcome != K36TR_PF_SPURIOUS &&
                                        (read_cr3() & PTE_ADDR) == as->pml4))
            f->flags |= K36TR_PFF_INVLPG;    /* (the demand-zero path does its own invlpg) */
        if (vm_stats.lab_mode) f->flags |= K36TR_PFF_LAB_MODE;
        if (va < USER_MIN_ADDR) f->flags |= K36TR_PFF_BELOW_MIN;
        f->pt_new = (uint8_t)pt_new;
        f->result = r;
        f->pte = now;
        f->seqno = vm_stats.faults;
        trace_event_emit(&e);
        walk_event(p, as, va);
        if (pt_new) {
            struct k36_trace_event a;
            trace_event_init(&a, K36TR_EV_VM_PTALLOC, p, 0);
            struct k36tr_vm_ptalloc *t = &a.u.vm_ptalloc;
            /* The walk creates missing tables from the top down, so the new ones are the
             * lowest pt_new levels: a new page table (level 1) covers 2 MiB, a new page
             * directory 1 GiB, a new PDPT 512 GiB. */
            uint64_t span = 1ULL << (12 + 9 * pt_new);
            t->addr = va;
            t->span_len = span;
            t->span_start = va & ~(span - 1);
            t->count = (uint32_t)pt_new;
            t->levels = (1u << (pt_new + 1)) - 2;
            t->pt_pages = (uint32_t)vm_pt_pages(as);
            t->free_frames = free1;
            t->cr3 = as->pml4;
            trace_event_emit(&a);
        }
    }
    frames_event(p, K36TR_FR_FAULT, (uint32_t)allocated, 0, (uint32_t)pt_new, 0,
                 data_pages ? (now & PTE_ADDR) : 0);
    return r;
}

/* ---- mmap, munmap, mprotect, brk, madvise -------------------------------------------- */

void trace_vm_before(struct addr_space *as, struct trace_vm_before *b) {
    b->rss = as ? as->rss_pages : 0;
    b->freed = vm_frames_freed;
    b->invlpg = vm_invlpg_count;
    b->free_frames = free_frames();
    b->brk = as ? as->brk : 0;
}

void trace_vm_map(int op, uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags, long ret,
                  const struct trace_vm_before *b) {
    struct proc *p = cur_proc;
    struct addr_space *as = p ? p->as : NULL;
    if (!as || !wants(M_VM | M_ALLOC, p)) return;
    uint32_t freed = (uint32_t)(vm_frames_freed - b->freed);
    uint32_t inv = (uint32_t)(vm_invlpg_count - b->invlpg);
    uint32_t free1 = free_frames();
    if (wants(M_VM, p)) {
        struct k36_trace_event e;
        trace_event_init(&e, K36TR_EV_VM_MAP, p, 0);
        struct k36tr_vm_map *m = &e.u.vm_map;
        m->op = (uint8_t)op;
        m->addr = op == K36TR_MAP_MMAP && ret >= 0 ? (uint64_t)ret : addr;
        m->len = len;
        m->ret = ret;
        m->prot = prot;
        m->flags = flags;
        m->rss_before = (uint32_t)b->rss;
        m->rss_after = (uint32_t)as->rss_pages;
        m->free_frames = free1;
        m->frames_freed = freed;
        m->invlpg = inv;
        struct vma *v = NULL;
        if (op == K36TR_MAP_BRK) {
            m->old_brk = b->brk;
            m->new_brk = as->brk;
            if (as->brk > as->brk_start) v = vm_find(as, as->brk - 1);
            else { m->vma_start = m->vma_end = as->brk_start; }
        } else if (op == K36TR_MAP_MMAP && ret >= 0) {
            v = vm_find(as, (uint64_t)ret);
        }
        if (v) { m->vma_start = v->start; m->vma_end = v->end; }
        trace_event_emit(&e);
        if (inv) tlb_event(p, K36TR_TLB_INVLPG, op, addr, len, inv, as->pml4);
    }
    uint32_t allocated = b->free_frames > free1 ? (uint32_t)(b->free_frames - free1) : 0;
    frames_event(p, K36TR_FR_MAP, allocated, freed, 0,
                 b->rss > as->rss_pages + freed ? (uint32_t)(b->rss - as->rss_pages - freed) : 0, 0);
}

/* ---- regions ---------------------------------------------------------------------------- */

static void region_snapshot(struct proc *p, struct addr_space *as, int why) {
    uint16_t count = 0, i = 0;
    for (struct vma *v = as->vmas; v; v = v->next) count++;
    for (struct vma *v = as->vmas; v; v = v->next, i++) {
        struct k36_trace_event e;
        trace_event_init(&e, K36TR_EV_VM_REGION, p, 0);
        struct k36tr_vm_region *r = &e.u.vm_region;
        r->start = v->start;
        r->end = v->end;
        r->prot = v->prot;
        r->vflags = v->flags;
        r->present = count_present(as, v->start, v->end);
        r->region = region_of(v);
        r->why = (uint8_t)why;
        r->index = i;
        r->count = count;
        r->brk_start = as->brk_start;
        r->brk = as->brk;
        r->cr3 = as->pml4;
        r->rss = (uint32_t)as->rss_pages;
        r->stack_max = as->stack_max;
        trace_event_emit(&e);
    }
}

void trace_vm_attach(struct proc *p) {
    if (p && p->as && wants(M_VM, p)) region_snapshot(p, p->as, K36TR_RGNWHY_ATTACH);
}

/* ---- fork, exec, exit ----------------------------------------------------------------- */

void trace_vm_fork(struct proc *parent, struct proc *child) {
    if (!wants(M_VM | M_ALLOC, parent) || !child->as) return;
    const struct vm_clone_stats *c = &vm_clone_last;
    if (wants(M_VM, parent)) {
        struct k36_trace_event e;
        trace_event_init(&e, K36TR_EV_VM_FORK, parent, 0);
        struct k36tr_vm_fork *f = &e.u.vm_fork;
        f->child_pid = child->pid;
        f->cow_pages = c->cow;
        f->write_protected = c->write_protected;
        f->shared_pages = c->shared;
        f->pt_pages = c->pt_pages;
        f->rss = (uint32_t)child->as->rss_pages;
        f->free_frames = free_frames();
        f->nvmas = (uint32_t)child->as->nvmas;
        f->parent_cr3 = parent->as ? parent->as->pml4 : 0;
        f->child_cr3 = child->as->pml4;
        f->tlb_flush = c->tlb_flush;
        trace_event_emit(&e);
        if (c->tlb_flush) tlb_event(parent, K36TR_TLB_FULL, 6, 0, 0, 0, f->parent_cr3);
    }
    frames_event(parent, K36TR_FR_FORK, c->pt_pages, 0, c->pt_pages, 0, 0);
}

void trace_vm_exec(struct proc *p, const char *path) {
    struct addr_space *as = p->as;
    if (!as || !wants(M_VM | M_ALLOC, p)) return;
    uint32_t pt = (uint32_t)vm_pt_pages(as);
    if (wants(M_VM, p)) {
        struct k36_trace_event e;
        trace_event_init(&e, K36TR_EV_VM_EXEC, p, 0);
        struct k36tr_vm_exec *x = &e.u.vm_exec;
        x->entry = proc_uframe(p)->rip;
        x->brk_start = as->brk_start;
        for (struct vma *v = as->vmas; v; v = v->next) {
            if (v->flags & VMA_STACK) { x->stack_start = v->start; x->stack_end = v->end; }
            x->nvmas++;
        }
        x->cr3 = as->pml4;
        x->rss = (uint32_t)as->rss_pages;
        x->pt_pages = pt;
        x->free_frames = free_frames();
        strlcpy(x->path, path, sizeof x->path);
        trace_event_emit(&e);
        region_snapshot(p, as, K36TR_RGNWHY_EXEC);
    }
    frames_event(p, K36TR_FR_EXEC, (uint32_t)as->rss_pages + pt, 0, pt, 0, 0);
}

void trace_vm_release(struct proc *p, struct addr_space *as, int why) {
    if (!as || !wants(M_VM | M_ALLOC, p)) { as_destroy(as); return; }
    uint32_t rss = (uint32_t)as->rss_pages, nvmas = (uint32_t)as->nvmas;
    uint64_t cr3 = as->pml4;
    struct vm_free_stats st;
    as_destroy_counted(as, &st);
    if (wants(M_VM, p)) {
        struct k36_trace_event e;
        trace_event_init(&e, K36TR_EV_VM_RELEASE, p, 0);
        struct k36tr_vm_release *r = &e.u.vm_release;
        r->freed = st.freed;
        r->unshared = st.unshared;
        r->pt_freed = st.pt_freed;
        r->rss = rss;
        r->free_frames = free_frames();
        r->why = (uint32_t)why;
        r->nvmas = nvmas;
        r->cr3 = cr3;
        trace_event_emit(&e);
    }
    frames_event(p, why == K36TR_REL_EXIT ? K36TR_FR_EXIT : K36TR_FR_EXEC, 0,
                 st.freed + st.pt_freed, 0, st.unshared, 0);
}
