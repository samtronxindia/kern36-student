/* tracefmt_vm - plain-language text for the virtual-memory trace events (see the header).
 *
 * Everything printed here is something the KERNEL recorded: the region of the address,
 * the decision it took, the frame it mapped, and for VM_WALK the tables, indexes and
 * entries its reference walk (the one behind vtop) found. Nothing here walks page tables;
 * the only arithmetic on an address is its 12-bit page offset. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "tracefmt_vm.h"

struct out { char *p; size_t cap, len; };

static void put(struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(struct out *o, const char *fmt, ...) {
    if (!o->cap || o->len >= o->cap - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    o->len += (size_t)n;
    if (o->len >= o->cap) o->len = o->cap - 1;
}

typedef unsigned long long ull;

const char *tfvm_region_name(int r) {
    static const char *n[] = { "none", "code", "data", "heap", "stack", "mmap", "shared" };
    return r >= 0 && r < 7 ? n[r] : "?";
}

const char *tfvm_outcome_name(int o) {
    switch (o) {
    case K36TR_PF_DEMAND_ZERO: return "demand-zero";
    case K36TR_PF_COW_COPY: return "copy-on-write";
    case K36TR_PF_COW_REUSE: return "copy-on-write (reused)";
    case K36TR_PF_SPURIOUS: return "already mapped";
    case K36TR_PF_SEGV_UNMAPPED: return "not mapped";
    case K36TR_PF_SEGV_PROT: return "protection";
    case K36TR_PF_OOM: return "out of memory";
    case K36TR_PF_LAB: return "lab5_page_fault";
    case K36TR_PF_LAB_REFUSED: return "lab5_page_fault refused";
    }
    return "?";
}

const char *tfvm_access_name(int a) {
    if (a & K36TR_VM_EXEC) return "execute";
    if (a & K36TR_VM_WRITE) return "write";
    return "read";
}

void tfvm_prot(char out[4], uint32_t prot) {
    out[0] = (prot & 1) ? 'r' : '-';
    out[1] = (prot & 2) ? 'w' : '-';
    out[2] = (prot & 4) ? 'x' : '-';
    out[3] = 0;
}

size_t tfvm_size(char *buf, size_t cap, uint64_t b) {
    static const char *u[] = { "bytes", "KiB", "MiB", "GiB", "TiB" };
    int i = 0;
    while (i < 4 && b >= 1024 && (b % 1024 == 0 || b >= 10 * 1024)) { b /= 1024; i++; }
    int n = snprintf(buf, cap, "%llu %s", (ull)b, u[i]);
    return n < 0 ? 0 : (size_t)n;
}

size_t tfvm_entry_flags(char *buf, size_t cap, uint64_t e, int level) {
    struct out o = { buf, cap, 0 };
    if (cap) buf[0] = 0;
    if (!(e & 1)) { put(&o, "- (not present)"); return o.len; }
    put(&o, "P");
    put(&o, (e & 2) ? " W" : " -");
    put(&o, (e & 4) ? " U" : " -");
    int big = (e & 0x80) && (level == 2 || level == 3);
    if (big) put(&o, " PS");
    if (e & 0x20) put(&o, " A");
    if ((e & 0x40) && (level == 1 || big)) put(&o, " D");
    if (e & 0x100) put(&o, " G");
    if (e & 0x200) put(&o, " SHARED");     /* kern36's software bit 9 (MAP_SHARED pages) */
    if (e & (1ULL << 63)) put(&o, " NX");
    return o.len;
}

static void size_put(struct out *o, uint64_t bytes) {
    char b[32];
    tfvm_size(b, sizeof b, bytes);
    put(o, "%s", b);
}

/* ---- VM_FAULT ------------------------------------------------------------------------- */

static void fault(struct out *o, const struct k36tr_vm_fault *f, int verbose) {
    const char *acc = tfvm_access_name(f->access);
    char prot[4];
    tfvm_prot(prot, f->vma_prot);
    if (f->source == K36TR_VMSRC_KERNEL) put(o, "page fault (kernel, for a system call): ");
    else put(o, "page fault: ");
    put(o, "%s %s 0x%llx ", acc, (f->access & K36TR_VM_EXEC) ? "at" :
        (f->access & K36TR_VM_WRITE) ? "to" : "of", (ull)f->addr);
    if (f->region != K36TR_RGN_NONE) {
        put(o, "(%s %s", tfvm_region_name(f->region), prot);
        if (f->flags & K36TR_PFF_STACK_GREW) put(o, ", the stack grew down to 0x%llx", (ull)f->vma_start);
        put(o, ")");
    } else if (f->flags & K36TR_PFF_BELOW_MIN) {
        put(o, "(no region: the first 64 KiB are never mapped, a NULL pointer)");
    } else if (f->addr >= 0x800000000000ULL) {
        put(o, "(no region: the kernel's half of the address space)");
    } else {
        put(o, "(no region: nothing mapped from 0x%llx to 0x%llx)", (ull)f->vma_start, (ull)f->vma_end);
    }
    put(o, " -> ");
    int segv = f->source == K36TR_VMSRC_USER ? 1 : 0;
    switch (f->outcome) {
    case K36TR_PF_DEMAND_ZERO:
        put(o, "demand-zero: new zeroed frame 0x%llx", (ull)f->frame);
        break;
    case K36TR_PF_COW_COPY:
        put(o, "copy-on-write: frame 0x%llx (shared by %u) copied to new frame 0x%llx",
            (ull)f->old_frame, f->old_refs, (ull)f->frame);
        break;
    case K36TR_PF_COW_REUSE:
        put(o, "copy-on-write, nobody else uses frame 0x%llx any more: made writable, no copy",
            (ull)f->frame);
        break;
    case K36TR_PF_SPURIOUS:
        put(o, "already mapped (a stale TLB entry): invlpg, nothing else");
        break;
    case K36TR_PF_SEGV_UNMAPPED:
        put(o, segv ? "SIGSEGV (address not mapped)" : "EFAULT for the system call (address not mapped)");
        break;
    case K36TR_PF_SEGV_PROT: {
        const char *why = (f->access & K36TR_VM_WRITE) && !(f->vma_prot & 2) ? "the region is not writable"
                        : (f->access & K36TR_VM_EXEC) && !(f->vma_prot & 4) ? "the region is not executable"
                        : "the region allows no access";
        put(o, segv ? "SIGSEGV (%s)" : "EFAULT for the system call (%s)", why);
        break;
    }
    case K36TR_PF_OOM:
        put(o, "out of memory: no free frame, the process is killed");
        break;
    case K36TR_PF_LAB:
        put(o, "your lab5_page_fault() mapped frame 0x%llx", (ull)f->frame);
        break;
    case K36TR_PF_LAB_REFUSED:
        put(o, "your lab5_page_fault() refused it -> %s", segv ? "SIGSEGV" : "EFAULT");
        break;
    default:
        put(o, "outcome %u", f->outcome);
    }
    if (f->pt_new) put(o, ", +%u page-table page%s", f->pt_new, f->pt_new > 1 ? "s" : "");
    if (verbose) {
        if (f->rip) put(o, "; rip 0x%llx", (ull)f->rip);
        put(o, "; pte 0x%016llx; resident %u pages; free frames %u", (ull)f->pte, f->rss, f->free_frames);
    }
}

/* ---- VM_WALK -------------------------------------------------------------------------- */

static const char *lname(int level) {
    static const char *n[] = { "", "PT  ", "PD  ", "PDPT", "PML4" };
    return level >= 1 && level <= 4 ? n[level] : "?";
}

static void walk(struct out *o, const struct k36tr_vm_walk *w, int verbose) {
    if (w->status == 2) { put(o, "translation of 0x%llx: not canonical", (ull)w->addr); return; }
    if (!verbose) {
        put(o, "translation of 0x%llx:", (ull)w->addr);
        for (int i = 0; i < w->nlevels; i++) {
            static const char *n[] = { "", "PT", "PD", "PDPT", "PML4" };
            put(o, " %s[%u]", n[4 - i], w->index[i]);
            if (i < w->nlevels - 1) put(o, " ->");
        }
        if (w->status == 0)
            put(o, " -> frame 0x%llx + offset 0x%03llx = physical 0x%llx", (ull)(w->phys & ~(w->page_size - 1)),
                (ull)(w->phys & (w->page_size - 1)), (ull)w->phys);
        else
            put(o, " -> not present at level %d", w->level);
        return;
    }
    put(o, "translation of 0x%016llx after the fault\n", (ull)w->addr);
    if (w->nlevels == 4)
        put(o, "  split: PML4 index %u, PDPT index %u, PD index %u, PT index %u, offset 0x%03llx\n",
            w->index[0], w->index[1], w->index[2], w->index[3], (ull)(w->addr & 0xfff));
    for (int i = 0; i < w->nlevels; i++) {
        char fl[64];
        int level = 4 - i;
        tfvm_entry_flags(fl, sizeof fl, w->entry[i], level);
        put(o, "  level %d %s table at phys 0x%-9llx entry [%3u] = 0x%016llx  %s\n", level, lname(level),
            (ull)w->table_pfn[i] << 12, w->index[i], (ull)w->entry[i], fl);
    }
    if (w->status != 0) {
        put(o, "  => not mapped: the level-%d entry is not present", w->level);
        return;
    }
    char sz[32];
    tfvm_size(sz, sizeof sz, w->page_size);
    uint64_t frame = w->phys & ~(w->page_size - 1);
    put(o, "  => %s page at frame 0x%llx + offset 0x%llx = physical 0x%llx; %s, %s, %s", sz,
        (ull)frame, (ull)(w->phys - frame), (ull)w->phys, (w->perm & 1) ? "writable" : "read-only",
        (w->perm & 2) ? "user" : "kernel only", (w->perm & 4) ? "executable" : "no-execute");
}

/* ---- VM_MAP --------------------------------------------------------------------------- */

static void prot_names(struct out *o, uint32_t prot) {
    if (!prot) { put(o, "PROT_NONE"); return; }
    const char *sep = "";
    if (prot & 1) { put(o, "PROT_READ"); sep = "|"; }
    if (prot & 2) { put(o, "%sPROT_WRITE", sep); sep = "|"; }
    if (prot & 4) put(o, "%sPROT_EXEC", sep);
}

static void err_put(struct out *o, int64_t ret) {
    static const struct { int e; const char *n; } t[] = { { 12, "ENOMEM" }, { 22, "EINVAL" },
        { 17, "EEXIST" }, { 19, "ENODEV" }, { 14, "EFAULT" }, { 1, "EPERM" } };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (-ret == t[i].e) { put(o, "-1 %s", t[i].n); return; }
    put(o, "-1 (errno %lld)", (long long)-ret);
}

static void map(struct out *o, const struct k36tr_vm_map *m, int verbose) {
    uint64_t pages = (m->len + 4095) / 4096;
    switch (m->op) {
    case K36TR_MAP_MMAP:
        put(o, "mmap(");
        size_put(o, m->len);
        put(o, ", ");
        prot_names(o, m->prot);
        put(o, ", %s) = ", (m->flags & 3) == 1 || (m->flags & 3) == 3 ? "MAP_SHARED" : "MAP_PRIVATE");
        if (m->ret < 0) { err_put(o, m->ret); break; }
        put(o, "0x%llx: new %s region 0x%llx-0x%llx, %llu page%s", (ull)m->ret,
            (m->flags & 3) == 1 || (m->flags & 3) == 3 ? "shared" : "mmap", (ull)m->vma_start,
            (ull)m->vma_end, (ull)pages, pages == 1 ? "" : "s");
        if (m->rss_after > m->rss_before)
            put(o, ", all %u present now (shared memory is filled at once)", m->rss_after - m->rss_before);
        else
            put(o, ", none present yet");
        break;
    case K36TR_MAP_MUNMAP:
        put(o, "munmap(0x%llx, ", (ull)m->addr);
        size_put(o, m->len);
        put(o, ") = ");
        if (m->ret < 0) { err_put(o, m->ret); break; }
        put(o, "0: %u present page%s unmapped, %u frame%s back to the free pool",
            m->rss_before - m->rss_after, m->rss_before - m->rss_after == 1 ? "" : "s",
            m->frames_freed, m->frames_freed == 1 ? "" : "s");
        if (m->invlpg) put(o, ", %u TLB entr%s invalidated", m->invlpg, m->invlpg == 1 ? "y" : "ies");
        break;
    case K36TR_MAP_MPROTECT:
        put(o, "mprotect(0x%llx, ", (ull)m->addr);
        size_put(o, m->len);
        put(o, ", ");
        prot_names(o, m->prot);
        put(o, ") = ");
        if (m->ret < 0) { err_put(o, m->ret); break; }
        put(o, "0");
        if (m->invlpg) put(o, ": %u TLB entr%s invalidated", m->invlpg, m->invlpg == 1 ? "y" : "ies");
        break;
    case K36TR_MAP_BRK:
        if (m->new_brk == m->old_brk) {
            if (m->addr && m->addr != m->old_brk) put(o, "brk(0x%llx) refused: the heap stays at 0x%llx",
                                                      (ull)m->addr, (ull)m->old_brk);
            else put(o, "brk: asked where the heap ends: 0x%llx", (ull)m->old_brk);
            break;
        }
        put(o, "brk: heap end 0x%llx -> 0x%llx (", (ull)m->old_brk, (ull)m->new_brk);
        if (m->new_brk > m->old_brk) { put(o, "+"); size_put(o, m->new_brk - m->old_brk); }
        else { put(o, "-"); size_put(o, m->old_brk - m->new_brk); }
        put(o, ")");
        if (m->new_brk > m->old_brk) put(o, ": heap region now 0x%llx-0x%llx, new pages not present yet",
                                         (ull)m->vma_start, (ull)m->vma_end);
        else if (m->frames_freed) put(o, ": %u frame%s back to the free pool", m->frames_freed,
                                      m->frames_freed == 1 ? "" : "s");
        break;
    case K36TR_MAP_DONTNEED:
        put(o, "madvise(0x%llx, ", (ull)m->addr);
        size_put(o, m->len);
        put(o, ", MADV_DONTNEED) = %lld: %u page%s dropped (zero-filled again on the next touch)",
            (long long)m->ret, m->rss_before - m->rss_after, m->rss_before - m->rss_after == 1 ? "" : "s");
        break;
    default:
        put(o, "address-space operation %u", m->op);
    }
    if (verbose) put(o, "; resident %u -> %u pages; free frames %u", m->rss_before, m->rss_after, m->free_frames);
}

/* ---- the rest ------------------------------------------------------------------------- */

int tracefmt_vm(const struct k36_trace_event *ev, char *out, size_t cap, int verbose) {
    if (ev->kind < 32 || ev->kind > 47 || !cap) return 0;
    struct out o = { out, cap, 0 };
    out[0] = 0;
    char p[4];
    switch (ev->kind) {
    case K36TR_EV_VM_FAULT:
        fault(&o, &ev->u.vm_fault, verbose);
        break;
    case K36TR_EV_VM_WALK:
        walk(&o, &ev->u.vm_walk, verbose);
        break;
    case K36TR_EV_VM_MAP:
        map(&o, &ev->u.vm_map, verbose);
        break;
    case K36TR_EV_VM_REGION: {
        const struct k36tr_vm_region *r = &ev->u.vm_region;
        uint64_t pages = (r->end - r->start) / 4096;
        tfvm_prot(p, r->prot);
        put(&o, "region %u of %u: 0x%llx-0x%llx %-6s %s ", r->index + 1, r->count, (ull)r->start,
            (ull)r->end, tfvm_region_name(r->region), p);
        size_put(&o, r->end - r->start);
        put(&o, ", %u of %llu page%s present", r->present, (ull)pages, pages == 1 ? "" : "s");
        if (verbose && r->index == 0) put(&o, "; page tables at 0x%llx (CR3); heap 0x%llx-0x%llx",
                                          (ull)r->cr3, (ull)r->brk_start, (ull)r->brk);
        break;
    }
    case K36TR_EV_VM_FORK: {
        const struct k36tr_vm_fork *f = &ev->u.vm_fork;
        put(&o, "fork -> child %d: %u page%s now shared copy-on-write (%u made read-only in both)",
            f->child_pid, f->cow_pages, f->cow_pages == 1 ? "" : "s", f->write_protected);
        if (f->shared_pages) put(&o, ", %u MAP_SHARED page%s shared writable", f->shared_pages,
                                 f->shared_pages == 1 ? "" : "s");
        put(&o, ", %u page-table page%s for the child", f->pt_pages, f->pt_pages == 1 ? "" : "s");
        if (f->tlb_flush) put(&o, "; parent's TLB flushed (CR3 reloaded)");
        if (verbose) put(&o, "; child CR3 0x%llx; free frames %u", (ull)f->child_cr3, f->free_frames);
        break;
    }
    case K36TR_EV_VM_EXEC: {
        const struct k36tr_vm_exec *x = &ev->u.vm_exec;
        put(&o, "exec %s: new address space, %u regions, %u pages present, entry 0x%llx, heap starts "
            "at 0x%llx, stack 0x%llx-0x%llx", x->path, x->nvmas, x->rss, (ull)x->entry, (ull)x->brk_start,
            (ull)x->stack_start, (ull)x->stack_end);
        if (verbose) put(&o, "; %u page-table pages; CR3 0x%llx; free frames %u", x->pt_pages, (ull)x->cr3,
                         x->free_frames);
        break;
    }
    case K36TR_EV_VM_RELEASE: {
        const struct k36tr_vm_release *r = &ev->u.vm_release;
        put(&o, "%s: address space freed: %u frame%s back to the free pool", r->why == K36TR_REL_EXEC ?
            "exec, old image" : "exit", r->freed, r->freed == 1 ? "" : "s");
        if (r->unshared) put(&o, ", %u still used by another process", r->unshared);
        put(&o, ", %u page-table page%s freed", r->pt_freed, r->pt_freed == 1 ? "" : "s");
        if (verbose) put(&o, "; free frames %u", r->free_frames);
        break;
    }
    case K36TR_EV_VM_PTALLOC: {
        const struct k36tr_vm_ptalloc *a = &ev->u.vm_ptalloc;
        static const char *what[] = { "", "a page table (level 1)", "a page directory and a page table",
                                      "a PDPT, a page directory and a page table" };
        put(&o, "new page-table page%s: %s, covering 0x%llx-0x%llx (", a->count > 1 ? "s" : "",
            a->count <= 3 ? what[a->count] : "?", (ull)a->span_start, (ull)(a->span_start + a->span_len));
        size_put(&o, a->span_len);
        put(&o, "); this process now has %u page-table pages", a->pt_pages);
        break;
    }
    case K36TR_EV_VM_TLB: {
        const struct k36tr_vm_tlb *t = &ev->u.vm_tlb;
        if (t->kind == K36TR_TLB_FULL)
            put(&o, "TLB: CR3 reloaded, every non-global TLB entry is gone%s",
                t->why == 6 ? " (fork made the parent's pages read-only)" : "");
        else
            put(&o, "TLB: invlpg for %u page%s in 0x%llx-0x%llx", t->pages, t->pages == 1 ? "" : "s",
                (ull)t->addr, (ull)(t->addr + t->len));
        break;
    }
    case K36TR_EV_VM_FRAMES: {
        const struct k36tr_vm_frames *f = &ev->u.vm_frames;
        static const char *why[] = { "?", "page fault", "mmap/munmap/brk", "fork", "exec", "exit" };
        put(&o, "frames (%s):", f->why <= 5 ? why[f->why] : "?");
        if (f->allocated) put(&o, " %u allocated", f->allocated);
        if (f->pt_allocated) put(&o, " (%u for page tables)", f->pt_allocated);
        if (f->freed) put(&o, " %u freed", f->freed);
        if (f->unshared) put(&o, " %u unshared", f->unshared);
        if (f->frame) put(&o, " [0x%llx]", (ull)f->frame);
        put(&o, "; free %u of %u, %u mapped by user programs", f->free_frames, f->total_frames, f->user_frames);
        break;
    }
    default:
        put(&o, "vm event %u", ev->kind);
    }
    return (int)o.len;
}
