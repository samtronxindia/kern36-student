/* Lab 5 tests (run by the user program lab5test through k36_labtest, system call 1102).
 *
 * Every test calls the student's functions in kernel/labs/lab5_paging.c and compares each
 * answer with the reference (lab5_ref.c). The first mismatch is explained in detail: the
 * address split into its indices, the four entries the reference walk used, what was
 * expected, what the student returned, and a hint. All walks run inside the lab 5 sandbox
 * (lab5_support.c), and lab5_map is only ever tried on scratch page tables, so a wrong
 * answer cannot damage the running kernel. */
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include "labs_internal.h"

static const char *level_name[5] = { "-", "PT", "PD", "PDPT", "PML4" };

/* ---- small utilities ------------------------------------------------------------------ */

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) {          /* xorshift64*: deterministic, so failures reproduce */
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 2685821657736338717ULL;
}

static void flags_str(uint64_t e, char *buf, size_t cap) {
    ksnprintf(buf, cap, "%s%s%s%s%s", (e & PTE_P) ? "P" : "-", (e & PTE_W) ? " W" : "",
              (e & PTE_U) ? " U" : "", (e & PTE_PS) ? " PS" : "", (e & PTE_NX) ? " NX" : "");
}

static const char *size_str(int level) {
    return level == 3 ? "1 GiB" : level == 2 ? "2 MiB" : "4 KiB";
}

static void print_result(const char *who, const struct lab5_result *r) {
    if (r->status == LAB5_MAPPED)
        kprintf("lab5:   %s mapped by a level-%d entry (%s page), phys 0x%lx, %s %s %s\n", who,
                r->level, size_str(r->level), r->phys, r->writable ? "writable" : "read-only",
                r->user ? "user" : "kernel-only", r->executable ? "executable" : "no-execute");
    else if (r->status == LAB5_NOT_PRESENT)
        kprintf("lab5:   %s NOT PRESENT at level %d (%s)\n", who, r->level,
                r->level >= 1 && r->level <= 4 ? level_name[r->level] : "?");
    else if (r->status == LAB5_NOT_CANONICAL)
        kprintf("lab5:   %s NOT CANONICAL\n", who);
    else
        kprintf("lab5:   %s status %d (%s)\n", who, r->status,
                r->status == -1 ? "lab5_walk is not implemented yet" : "not a LAB5_* value");
}

/* The address split into its parts, and every entry the reference walk looked at. */
static void print_walk(uint64_t pml4, uint64_t va) {
    struct k36_vtop t;
    lab5_ref_translate(pml4, va, NULL, &t);
    kprintf("lab5:   va 0x%016lx = PML4 index %u, PDPT index %u, PD index %u, PT index %u, offset 0x%03lx\n",
            va, lab5_ref_index(va, 4), lab5_ref_index(va, 3), lab5_ref_index(va, 2),
            lab5_ref_index(va, 1), va & 0xFFF);
    for (int i = 0; i < t.nlevels; i++) {
        char f[32];
        flags_str(t.lv[i].entry, f, sizeof f);
        kprintf("lab5:   level %u %-4s table 0x%lx [%3u] = 0x%016lx  (%s)\n", t.lv[i].level,
                level_name[t.lv[i].level], t.lv[i].table, t.lv[i].index, t.lv[i].entry, f);
    }
}

static int same(const struct lab5_result *a, const struct lab5_result *b) {
    if (a->status != b->status) return 0;
    if (a->status == LAB5_NOT_CANONICAL) return 1;
    if (a->level != b->level) return 0;
    if (a->status == LAB5_NOT_PRESENT) return 1;
    return a->phys == b->phys && !a->writable == !b->writable && !a->user == !b->user &&
           !a->executable == !b->executable;
}

static void hint(uint64_t pml4, uint64_t va, const struct lab5_result *ref, const struct lab5_result *me) {
    struct k36_vtop t;
    lab5_ref_translate(pml4, va, NULL, &t);
    const char *h = NULL;
    char buf[360];
    for (int level = 4; level >= 1; level--)
        if (lab5_index(va, level) != lab5_ref_index(va, level)) {
            ksnprintf(buf, sizeof buf, "your lab5_index(va, %d) returns %u, but the level-%d index of this "
                      "address is %u: fix lab5_index first (test 'index').", level, lab5_index(va, level),
                      level, lab5_ref_index(va, level));
            kprintf("lab5:   hint: %s\n", buf);
            return;
        }
    if (me->status == -1) {
        h = "lab5_walk is still the starter code.";
    } else if (ref->status == LAB5_NOT_CANONICAL) {
        h = "this address is not canonical (bits 63..47 are not all equal): report LAB5_NOT_CANONICAL before walking.";
    } else if (me->status == LAB5_NOT_CANONICAL) {
        h = "this address IS canonical; check lab5_is_canonical.";
    } else if (ref->status == LAB5_NOT_PRESENT && me->status == LAB5_MAPPED) {
        ksnprintf(buf, sizeof buf, "the level-%d entry has P = 0, so the walk must stop there with "
                  "LAB5_NOT_PRESENT. Do you test PTE_P before using an entry?", ref->level);
        h = buf;
    } else if (ref->status == LAB5_NOT_PRESENT && me->status == LAB5_NOT_PRESENT) {
        ksnprintf(buf, sizeof buf, "the walk must stop at the FIRST entry with P = 0, which is at "
                  "level %d; r->level must be that level.", ref->level);
        h = buf;
    } else if (ref->status == LAB5_MAPPED && me->status == LAB5_NOT_PRESENT && me->level < ref->level) {
        ksnprintf(buf, sizeof buf, "the level-%d entry has PS set: it maps a %s page by itself and "
                  "there is no lower table to follow. Check PTE_PS at levels 3 and 2.",
                  ref->level, size_str(ref->level));
        h = buf;
    } else if (ref->status == LAB5_MAPPED && me->status == LAB5_NOT_PRESENT) {
        ksnprintf(buf, sizeof buf, "every entry on the path above is present, but you stopped at "
                  "level %d. Check the index you use at that level and the table address you "
                  "followed (entry & PTE_ADDR).", me->level);
        h = buf;
    } else if (ref->level != me->level) {
        if (ref->level > 1 && me->level < ref->level)
            ksnprintf(buf, sizeof buf, "the level-%d entry has PS set: it maps a %s page by "
                      "itself and there is no lower table. Check PTE_PS at levels 3 and 2.",
                      ref->level, size_str(ref->level));
        else
            ksnprintf(buf, sizeof buf, "your walk stopped at level %d, but that entry has PS = 0, "
                      "so it points to another table. Only levels 3 and 2 can map large pages, and "
                      "only when PTE_PS is set.", me->level);
        h = buf;
    } else if (ref->phys != me->phys) {
        uint64_t size = 1ULL << (12 + 9 * (ref->level - 1));
        uint64_t leaf = t.nlevels > 0 ? t.lv[t.nlevels - 1].entry : 0;
        uint64_t low = leaf & PTE_ADDR & (size - 1);    /* address bits below a large frame */
        if (ref->level > 1 && low && me->phys == ref->phys + low)
            ksnprintf(buf, sizeof buf, "the leaf is a %s page entry with bit 12 set: in a large-page entry "
                      "that is the PAT bit (memory type), not part of the address, and you added it to "
                      "the frame (0x%lx too much). Keep only the frame bits: "
                      "frame = entry & PTE_ADDR & ~(size - 1).", size_str(ref->level), low);
        else if ((ref->phys & ~(size - 1)) == (me->phys & ~(size - 1)))
            ksnprintf(buf, sizeof buf, "the frame is right but the offset is wrong: in a %s page the "
                      "offset is va & 0x%lx.", size_str(ref->level), size - 1);
        else if ((ref->phys & (size - 1)) == (me->phys & (size - 1)))
            ksnprintf(buf, sizeof buf, "the offset is right but the frame is wrong: the frame is "
                      "entry & PTE_ADDR%s (bits 63..52 hold NX and ignored bits).",
                      ref->level > 1 ? " & ~(page size - 1)" : "");
        else
            ksnprintf(buf, sizeof buf, "phys = frame (from the leaf entry) + offset (low bits of va); "
                      "for a %s page the offset has %d bits.", size_str(ref->level), 12 + 9 * (ref->level - 1));
        h = buf;
    } else {
        h = "the permissions must combine ALL levels: writable only if W is set in every entry, "
            "user only if U is set in every entry, not executable if ANY entry has NX.";
    }
    kprintf("lab5:   hint: %s\n", h);
}

/* Compare the student's walk with the reference for one address. Returns 1 if equal. On
 * the first mismatch of a test (*reported == 0) it prints the full explanation. */
static int check_walk(uint64_t pml4, uint64_t va, int *reported, const char *what) {
    struct lab5_result ref, me;
    lab5_ref_translate(pml4, va, &ref, NULL);
    memset(&me, 0x5A, sizeof me);
    int errs0 = lab5_sandbox_errors();
    int rv = lab5_walk(pml4, va, &me);
    int sb_err = lab5_sandbox_errors() != errs0;
    int ok = same(&ref, &me) && rv == me.status && !sb_err;
    if (!ok && !*reported) {
        *reported = 1;
        kprintf("lab5: FIRST MISMATCH (%s) at va 0x%016lx:\n", what, va);
        print_walk(pml4, va);
        print_result("expected:", &ref);
        print_result("yours:   ", &me);
        if (rv != me.status) kprintf("lab5:   (and lab5_walk returned %d but r->status is %d: return r->status)\n", rv, me.status);
        if (sb_err) kprintf("lab5:   your walk made a mistake: %s\n", lab5_sandbox_message());
        hint(pml4, va, &ref, &me);
    }
    return ok;
}

struct walk_tally { int n, bad, reported; };

static void walk_one(struct walk_tally *t, uint64_t pml4, uint64_t va, const char *what) {
    t->n++;
    if (!check_walk(pml4, va, &t->reported, what)) t->bad++;
}

static int walk_report(const char *name, struct walk_tally *t) {
    if (t->bad) kprintf("lab5: %s: %d of %d addresses translated differently from the reference\n", name, t->bad, t->n);
    else kprintf("lab5: %s: all %d addresses translated exactly like the reference\n", name, t->n);
    return t->bad ? 1 : 0;
}

/* ---- test 1: lab5_index ------------------------------------------------------------- */

static int t_index(void) {
    int n = 0, bad = 0;
    uint64_t fixed[] = { 0, 0xFFF, 0x1000, 0x1FF000, 0x200000, 0x3FFFFFFF, 0x40000000,
                         0x7FFFFFFFFF, 0x8000000000, 0x00007FFFFFFFFFFFULL, 0xFFFF800000000000ULL,
                         0xFFFFFFFF80000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0x0000123456789ABCULL };
    for (int i = 0; i < 2000; i++) {
        uint64_t va = i < (int)(sizeof fixed / sizeof fixed[0]) ? fixed[i] : rnd();
        for (int level = 1; level <= 4; level++) {
            unsigned want = lab5_ref_index(va, level), got = lab5_index(va, level);
            n++;
            if (got == want) continue;
            if (bad++ == 0) {
                kprintf("lab5: FIRST MISMATCH: lab5_index(0x%016lx, %d) returned %u, expected %u "
                        "(bits %d..%d of the address)\n", va, level, got, want,
                        12 + 9 * (level - 1) + 8, 12 + 9 * (level - 1));
                for (int l2 = 1; l2 <= 4; l2++)
                    if (l2 != level && lab5_ref_index(va, l2) == got && got != 0)
                        kprintf("lab5:   hint: %u is the index for level %d: check the shift for level %d "
                                "(12 + 9 * (level - 1)).\n", got, l2, level);
                if (got > 511) kprintf("lab5:   hint: an index is 9 bits (0..511): mask with & 0x1FF.\n");
            }
        }
    }
    if (bad) kprintf("lab5: index: %d of %d (address, level) pairs wrong\n", bad, n);
    else kprintf("lab5: index: all %d (address, level) pairs correct\n", n);
    return bad ? 1 : 0;
}

/* ---- test 2: lab5_is_canonical ------------------------------------------------------ */

static int t_canonical(void) {
    uint64_t fixed[] = { 0, 1, 0x00007FFFFFFFFFFFULL, 0x0000800000000000ULL, 0x0000FFFFFFFFFFFFULL,
                         0x0001000000000000ULL, 0x8000000000000000ULL, 0xFFFF7FFFFFFFFFFFULL,
                         0xFFFF800000000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0x00007FFFFFFFF000ULL,
                         0xFFFF000000000000ULL, 0x7FFFFFFFFFFFFFFFULL, 0xFFFFC00000000000ULL };
    int n = 0, bad = 0;
    for (int i = 0; i < 1000; i++) {
        uint64_t va;
        if (i < (int)(sizeof fixed / sizeof fixed[0])) va = fixed[i];
        else if (i % 3 == 0) va = rnd() & 0x00007FFFFFFFFFFFULL;           /* canonical low */
        else if (i % 3 == 1) va = rnd() | 0xFFFF800000000000ULL;           /* canonical high */
        else va = rnd();                                                   /* mostly not */
        int want = lab5_ref_canonical(va), got = lab5_is_canonical(va);
        n++;
        if ((got == 1) == (want == 1) && (got == 0 || got == 1)) continue;
        if (bad++ == 0) {
            kprintf("lab5: FIRST MISMATCH: lab5_is_canonical(0x%016lx) returned %d, expected %d\n", va, got, want);
            if (got != 0 && got != 1) kprintf("lab5:   hint: return exactly 1 (canonical) or 0 (not)%s.\n",
                                              got == -1 ? "; the function is still the starter code" : "");
            else kprintf("lab5:   hint: canonical means bits 63..47 (17 bits) are all 0 or all 1: "
                         "va >> 47 is 0 or 0x1FFFF.\n");
        }
    }
    if (bad) kprintf("lab5: canonical: %d of %d addresses wrong\n", bad, n);
    else kprintf("lab5: canonical: all %d addresses correct\n", n);
    return bad ? 1 : 0;
}

/* ---- test 3: the caller's user address space ----------------------------------------- */

static int t_walk_user(void) {
    struct proc *p = proc_current();
    if (!p || !p->as) { kprintf("lab5: walk-user: no user address space\n"); return 1; }
    uint64_t pml4 = p->as->pml4;
    struct walk_tally t = { 0, 0, 0 };
    lab5_sandbox_begin(LAB5_SB_READ, pml4);
    for (struct vma *v = p->as->vmas; v; v = v->next) {
        uint64_t len = v->end - v->start, npages = len / PAGE_SIZE;
        uint64_t step = npages > 128 ? npages / 128 : 1;
        walk_one(&t, pml4, v->start, "start of a region");
        walk_one(&t, pml4, v->end - 1, "last byte of a region");
        walk_one(&t, pml4, v->start - 1, "just below a region");
        walk_one(&t, pml4, v->end, "just above a region");
        for (uint64_t i = 0; i < npages; i += step)
            walk_one(&t, pml4, v->start + i * PAGE_SIZE + (rnd() & 0xFFF), "inside a region");
        for (int i = 0; i < 8; i++)
            walk_one(&t, pml4, v->start + rnd() % len, "inside a region");
    }
    uint64_t fixed[] = { 0, 0x1000, 0x10000, 0x400000, 0x00007FFFFFFFFFFFULL, 0x00007FFFFFFFF000ULL,
                         0x0000008000000000ULL, 0x0000000040000000ULL };
    for (unsigned i = 0; i < sizeof fixed / sizeof fixed[0]; i++) walk_one(&t, pml4, fixed[i], "fixed user address");
    for (int i = 0; i < 1500; i++) walk_one(&t, pml4, rnd() & 0x00007FFFFFFFFFFFULL, "random user address");
    lab5_sandbox_end();
    return walk_report("walk-user", &t);
}

/* ---- test 4: the kernel half (large pages in the direct map) --------------------------- */

static int t_walk_kernel(void) {
    struct proc *p = proc_current();
    uint64_t pml4 = p && p->as ? p->as->pml4 : vm_kernel_pml4();
    struct walk_tally t = { 0, 0, 0 };
    int local = 0;
    void *heap = kmalloc(64);
    uint64_t ram = pmm_page_limit() * PAGE_SIZE, lim = vmm_hhdm_limit();
    uint64_t kstack_top = p ? p->kstack_top : 0;
    uint64_t fixed[] = {
        VMM_HHDM_BASE, VMM_HHDM_BASE + 0x1234, VMM_HHDM_BASE + 0x1FFFFF, VMM_HHDM_BASE + 0x200000,
        VMM_HHDM_BASE + 0x3FFFFFFF, VMM_HHDM_BASE + 0x40000000 + 0x2345, VMM_HHDM_BASE + ram / 2,
        VMM_HHDM_BASE + ram - 1, VMM_HHDM_BASE + lim - 1, VMM_HHDM_BASE + lim, VMM_HHDM_BASE + lim + 0x40000000,
        (uint64_t)&lab5_run_test, (uint64_t)&vm_stats, (uint64_t)&local, (uint64_t)heap,
        kstack_top - 8, kstack_top - KSTACK_SIZE, kstack_top - KSTACK_SIZE - 1, kstack_top + 1,
        VMM_MMIO_BASE, VMM_MMIO_BASE + 0x1000, VMM_HEAP_BASE, VMM_HEAP_BASE + 0x10000,
        KSTACK_REGION, 0xFFFF900000000000ULL, 0xFFFFFFFF80000000ULL, 0xFFFFFFFF80100000ULL,
        0xFFFFFFFFFFFFF000ULL, 0xFFFFFFFFFFFFFFFFULL,
    };
    lab5_sandbox_begin(LAB5_SB_READ, pml4);
    for (unsigned i = 0; i < sizeof fixed / sizeof fixed[0]; i++) walk_one(&t, pml4, fixed[i], "kernel address");
    for (int i = 0; i < 600; i++)       /* the direct map: 2 MiB or 1 GiB pages */
        walk_one(&t, pml4, VMM_HHDM_BASE + rnd() % ram, "direct map (large pages)");
    for (int i = 0; i < 200; i++)       /* kernel image and heap: 4 KiB pages */
        walk_one(&t, pml4, ((uint64_t)&lab5_run_test & ~0xFFFFFULL) + (rnd() & 0x3FFFFF), "kernel image");
    for (int i = 0; i < 400; i++)
        walk_one(&t, pml4, rnd() | 0xFFFF800000000000ULL, "random kernel-half address");
    lab5_sandbox_end();
    kfree(heap);
    return walk_report("walk-kernel", &t);
}

/* ---- test 5: synthetic page tables with every special case --------------------------- */

#define SYN_PAGES 10
static uint64_t syn[SYN_PAGES];

static uint64_t *syn_t(int i) { return phys_to_virt(syn[i]); }

/* Builds a small tree that is never loaded into CR3 (fake frames are never touched):
 *  PML4[1]   -> PDPT A (P W U)
 *     A[0]   1 GiB page, P W U NX, frame 0x40000000
 *     A[1]   -> PD B (P U, NOT writable)
 *        B[0] 2 MiB page P W U, frame 0x00600000         -> read-only (B is not writable)
 *        B[1] -> PT C (P W U NX)
 *           C[0] 4 KiB P W U frame 0x123000               -> not executable (NX in B[1])
 *           C[1] not present;  C[2] = 0xdeadb000 with P = 0 (still not present)
 *        B[2] not present
 *        B[3] -> PT D (P W, NOT user):  D[5] 4 KiB P W U   -> kernel-only
 *     A[2]   not present
 *  PML4[2]   not present
 *  PML4[3]   -> PDPT E (P W U): E[0] 1 GiB P U (no W), E[1] -> PD F: F[0] 2 MiB P W U NX
 *  PML4[300] -> PDPT G (P W): G[5] 1 GiB P W, frame 0x80000000  (kernel half)
 *  PML4[4]   -> PDPT H (P W U): H[0] 1 GiB P W U + PAT (bit 12), frame 0x100000000;
 *                               H[1] -> PD I: I[0] 2 MiB P W U + PAT, frame 0x00E00000
 *               (bit 12 of a large-page entry is the PAT bit, not an address bit: a walk that
 *                does not mask the frame with ~(size - 1) gets these two wrong)
 * Hidden variant (pat != 0): bit 12 (PAT) set in the other large-page entries too, bit 7
 * (PAT, not PS!) set in a 4 KiB entry. */
static int build_synthetic(int pat) {
    for (int i = 0; i < SYN_PAGES; i++) {
        syn[i] = pmm_alloc_page();
        if (!syn[i]) return -1;
        memset(phys_to_virt(syn[i]), 0, PAGE_SIZE);
    }
    uint64_t P = PTE_P, W = PTE_W, U = PTE_U, PS = PTE_PS, NX = pt_nx_bit(), PAT = pat ? (1ULL << 12) : 0;
    uint64_t *R = syn_t(0), *A = syn_t(1), *B = syn_t(2), *C = syn_t(3), *D = syn_t(4),
             *E = syn_t(5), *F = syn_t(6), *G = syn_t(7), *H = syn_t(8), *I = syn_t(9);
    R[1] = syn[1] | P | W | U;
    A[0] = 0x40000000 | P | W | U | NX | PS | PAT;
    A[1] = syn[2] | P | U;
    B[0] = 0x00600000 | P | W | U | PS | PAT;
    B[1] = syn[3] | P | W | U | NX;
    C[0] = 0x123000 | P | W | U | (pat ? PTE_PS : 0);
    C[2] = 0xdeadb000 | W | U;
    B[3] = syn[4] | P | W;
    D[5] = 0x777000 | P | W | U;
    R[3] = syn[5] | P | W | U;
    E[0] = 0xC0000000 | P | U | PS | PAT;
    E[1] = syn[6] | P | W | U;
    F[0] = 0x00A00000 | P | W | U | NX | PS | PAT;
    R[300] = syn[7] | P | W;
    G[5] = 0x80000000 | P | W | PS | PAT;
    R[4] = syn[8] | P | W | U;
    H[0] = 0x100000000ULL | P | W | U | PS | (1ULL << 12);
    H[1] = syn[9] | P | W | U;
    I[0] = 0x00E00000 | P | W | U | PS | (1ULL << 12);
    return 0;
}

static void free_synthetic(void) {
    for (int i = 0; i < SYN_PAGES; i++) if (syn[i]) pmm_free_page(syn[i]);
    memset(syn, 0, sizeof syn);
}

static uint64_t va_of(unsigned i4, unsigned i3, unsigned i2, unsigned i1, uint64_t off) {
    uint64_t va = ((uint64_t)i4 << 39) | ((uint64_t)i3 << 30) | ((uint64_t)i2 << 21) | ((uint64_t)i1 << 12) | off;
    return (va & (1ULL << 47)) ? va | 0xFFFF000000000000ULL : va;
}

static int t_walk_synthetic(int pat) {
    if (build_synthetic(pat) < 0) { free_synthetic(); kprintf("lab5: out of memory\n"); return 1; }
    uint64_t root = syn[0];
    struct walk_tally t = { 0, 0, 0 };
    lab5_sandbox_begin(LAB5_SB_READ, root);
    struct { uint64_t va; const char *what; } cases[] = {
        { va_of(1, 0, 0, 0, 0), "1 GiB page, start" },
        { va_of(1, 0, 300, 17, 0x9AB), "1 GiB page, offset 0x25a119ab" },
        { va_of(1, 0, 511, 511, 0xFFF), "1 GiB page, last byte" },
        { va_of(1, 1, 0, 0, 0x10), "2 MiB page in a read-only PD" },
        { va_of(1, 1, 0, 300, 0x7FF), "2 MiB page, offset 0x12c7ff" },
        { va_of(1, 1, 1, 0, 0x234), "4 KiB page below an NX entry" },
        { va_of(1, 1, 1, 1, 0), "PTE not present" },
        { va_of(1, 1, 1, 2, 0x10), "PTE with an address but P = 0" },
        { va_of(1, 1, 1, 3, 0), "PTE not present (empty)" },
        { va_of(1, 1, 2, 0, 0), "PD entry not present" },
        { va_of(1, 1, 3, 5, 0x456), "4 KiB page below a kernel-only PD entry" },
        { va_of(1, 1, 3, 6, 0x456), "PTE not present under a kernel-only PD entry" },
        { va_of(1, 2, 0, 0, 0), "PDPT entry not present" },
        { va_of(1, 511, 0, 0, 0), "PDPT entry not present (last)" },
        { va_of(2, 0, 0, 0, 0x123), "PML4 entry not present" },
        { va_of(0, 0, 0, 0, 0), "PML4 entry 0 not present" },
        { va_of(3, 0, 5, 9, 0x10), "1 GiB page, not writable" },
        { va_of(3, 1, 0, 3, 0x333), "2 MiB page with NX only in the leaf" },
        { va_of(3, 1, 1, 0, 0), "PD entry not present (F[1])" },
        { va_of(300, 5, 1, 2, 0x3), "kernel-half 1 GiB page" },
        { va_of(300, 6, 0, 0, 0), "kernel-half PDPT entry not present" },
        { va_of(4, 0, 7, 3, 0x123), "1 GiB page whose entry has the PAT bit (bit 12) set" },
        { va_of(4, 0, 511, 511, 0xFFF), "last byte of a 1 GiB page with the PAT bit set" },
        { va_of(4, 1, 0, 5, 0x456), "2 MiB page whose entry has the PAT bit (bit 12) set" },
        { 0x0000800000000000ULL, "non-canonical (first one above user space)" },
        { 0x0000800000400000ULL | (1ULL << 39), "non-canonical with a PML4 index that exists" },
        { 0xFFFF000000001000ULL, "non-canonical (high)" },
        { 0x8000000000000000ULL, "non-canonical (bit 63 only)" },
        { va_of(1, 0, 3, 4, 5) | 0x0001000000000000ULL, "non-canonical, else a mapped 1 GiB page" },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) walk_one(&t, root, cases[i].va, cases[i].what);
    for (int i = 0; i < 300; i++) {      /* random addresses in the interesting PML4 slots */
        unsigned slots[] = { 0, 1, 2, 3, 4, 300 };
        uint64_t va = va_of(slots[rnd() % 6], (unsigned)(rnd() % 4), (unsigned)(rnd() % 4),
                            (unsigned)(rnd() % 8), rnd() & 0xFFF);
        walk_one(&t, root, va, "random address in the synthetic tree");
    }
    lab5_sandbox_end();
    free_synthetic();
    return walk_report(pat ? "walk-pat (hidden)" : "walk-synthetic", &t);
}

/* ---- test 6: lab5_map on scratch page tables ---------------------------------------- */

struct mapping { uint64_t va, pa, flags; };

/* Check that va now maps pa with exactly `flags`, and that every intermediate entry on the
 * way is P|W(|U). Returns 1 if fine, else prints why. */
static int verify_mapping(uint64_t root, const struct mapping *m, const char *ctx) {
    struct k36_vtop t;
    lab5_ref_translate(root, m->va, NULL, &t);
    uint64_t want_leaf = (m->pa & PTE_ADDR) | PTE_P | m->flags;
    uint64_t want_mid = PTE_P | PTE_W | (m->va < USER_TOP ? PTE_U : 0);
    if (t.status != K36_VTOP_MAPPED || t.level != 1) {
        kprintf("lab5: map (%s): after lab5_map(va 0x%lx -> pa 0x%lx) the address is not mapped "
                "by a 4 KiB entry. The reference walk sees:\n", ctx, m->va, m->pa);
        print_walk(root, m->va);
        return 0;
    }
    for (int i = 0; i < 3; i++) {
        uint64_t e = t.lv[i].entry;
        if ((e & (PTE_P | PTE_W | PTE_U | PTE_PS)) != want_mid) {
            char f[32], g[32];
            flags_str(e, f, sizeof f);
            flags_str(want_mid, g, sizeof g);
            kprintf("lab5: map (%s): va 0x%lx: the level-%u (%s) entry has flags %s, expected %s.\n",
                    ctx, m->va, t.lv[i].level, level_name[t.lv[i].level], f, g);
            kprintf("lab5:   hint: a new intermediate entry is new_table | PTE_P | PTE_W, plus PTE_U for "
                    "user addresses (va < USER_TOP); the leaf alone decides what is allowed.\n");
            print_walk(root, m->va);
            return 0;
        }
    }
    if (t.lv[3].entry != want_leaf) {
        kprintf("lab5: map (%s): va 0x%lx: the PTE is 0x%016lx, expected 0x%016lx = (pa & PTE_ADDR) "
                "| PTE_P | flags (flags were 0x%lx)\n", ctx, m->va, t.lv[3].entry, want_leaf, m->flags);
        print_walk(root, m->va);
        return 0;
    }
    return 1;
}

static int count_tables(uint64_t table, int level) {
    if (level == 1) return 1;
    int n = 1;
    uint64_t *t = phys_to_virt(table);
    for (int i = 0; i < (level == 4 ? 256 : 512); i++)
        if ((t[i] & PTE_P) && !(t[i] & PTE_PS)) n += count_tables(t[i] & PTE_ADDR, level - 1);
    return n;
}

static int map_call(uint64_t root, const struct mapping *m, int *fails, const char *ctx) {
    int e0 = lab5_sandbox_errors();
    int r = lab5_map(root, m->va, m->pa, m->flags);
    if (lab5_sandbox_errors() != e0) {
        if ((*fails)++ == 0)
            kprintf("lab5: map (%s): lab5_map(va 0x%lx, pa 0x%lx) made a mistake: %s\n", ctx, m->va, m->pa,
                    lab5_sandbox_message());
        return -2;
    }
    return r;
}

static int t_map(int hidden) {
    int fails = 0;
    uint64_t pages[8] = { 0 };
    uint64_t root = pmm_alloc_page(), root2 = pmm_alloc_page();
    if (!root || !root2) { kprintf("lab5: out of memory\n"); return 1; }
    /* root: a real address space (kernel half shared), so it can be loaded into CR3 for the
     * read/write check. root2: a private tree with nothing in it, for kernel-half mappings. */
    memset(phys_to_virt(root), 0, PAGE_SIZE / 2);
    memcpy((uint64_t *)phys_to_virt(root) + 256, (uint64_t *)phys_to_virt(vm_kernel_pml4()) + 256, PAGE_SIZE / 2);
    memset(phys_to_virt(root2), 0, PAGE_SIZE);
    for (int i = 0; i < 8; i++) {
        pages[i] = pmm_alloc_page();
        if (!pages[i]) { kprintf("lab5: out of memory\n"); fails++; goto out; }
        memset(phys_to_virt(pages[i]), 0, PAGE_SIZE);
    }
    uint64_t NX = pt_nx_bit();
    struct mapping m[] = {
        { 0x0000000040000000ULL, pages[0], PTE_W },             /* new PDPT, PD, PT */
        { 0x0000000040001000ULL, pages[1], PTE_W },             /* same PT */
        { 0x0000000040200000ULL, pages[2], PTE_W | NX },        /* same PD, new PT */
        { 0x0000008000005000ULL, pages[3], 0 },                 /* another PML4 entry, read-only */
        { 0x00007FFFFFFFF000ULL, pages[4], PTE_W | PTE_U | NX },/* the last user page */
        { 0x0000000000400000ULL, pages[5], PTE_U },             /* PML4 0 again, new PDPT entry 0 */
    };
    int nm = (int)(sizeof m / sizeof m[0]);
    lab5_sandbox_begin(LAB5_SB_MAP, root);
    for (int i = 0; i < nm && !fails; i++) {
        int before = lab5_sandbox_pool_used();
        int r = map_call(root, &m[i], &fails, "new mapping");
        if (r == -2) break;
        if (r != 0) {
            kprintf("lab5: map: lab5_map(va 0x%lx, pa 0x%lx, flags 0x%lx) returned %d, expected 0%s\n",
                    m[i].va, m[i].pa, m[i].flags, r, r == -1 && before == 0 && i == 0 ? " (still the starter code?)" : "");
            fails++;
            break;
        }
        if (!verify_mapping(root, &m[i], "new mapping")) { fails++; break; }
        /* tables allocated: exactly the missing ones */
        int want_new = count_tables(root, 4) - 1 - before;
        int got_new = lab5_sandbox_pool_used() - before;
        if (got_new != want_new) {
            kprintf("lab5: map: lab5_map(va 0x%lx) allocated %d new table(s) but only %d were missing "
                    "(%d are linked into the tree).\n", m[i].va, got_new, want_new < 0 ? 0 : want_new,
                    count_tables(root, 4) - 1);
            kprintf("lab5:   hint: allocate a table only when the entry does not have PTE_P; otherwise "
                    "follow it (entry & PTE_ADDR).\n");
            fails++;
            break;
        }
        for (int j = 0; j < i; j++)          /* earlier mappings must be untouched */
            if (!verify_mapping(root, &m[j], "an EARLIER mapping, after a later lab5_map")) { fails++; break; }
    }
    /* replace an existing mapping */
    if (!fails) {
        struct mapping again = { m[1].va, pages[6], PTE_W | NX };
        int before = lab5_sandbox_pool_used();
        int r = map_call(root, &again, &fails, "replacing a mapping");
        if (r == 0 && verify_mapping(root, &again, "replacing a mapping")) {
            if (lab5_sandbox_pool_used() != before) {
                kprintf("lab5: map: replacing the mapping of 0x%lx allocated new tables; every table on "
                        "the path already existed.\n", again.va);
                fails++;
            }
            m[1] = again;
        } else if (r != -2) {
            if (r != 0) kprintf("lab5: map: replacing an existing mapping returned %d, expected 0\n", r);
            fails++;
        }
    }
    /* a large page in the way: lab5_map must refuse (-1) and change nothing */
    if (!fails) {
        uint64_t pdpt = lab5_alloc_table();
        memset(phys_to_virt(pdpt), 0, PAGE_SIZE);
        uint64_t *R = phys_to_virt(root), *T = phys_to_virt(pdpt);
        R[3] = pdpt | PTE_P | PTE_W | PTE_U;
        T[0] = 0x40000000 | PTE_P | PTE_W | PTE_U | PTE_PS;
        uint64_t saved = T[0];
        struct mapping big = { va_of(3, 0, 7, 9, 0), pages[7], PTE_W };
        int r = map_call(root, &big, &fails, "a 1 GiB page in the way");
        if (r != -2 && (r != -1 || T[0] != saved)) {
            kprintf("lab5: map: va 0x%lx lies inside a 1 GiB page (PDPT entry with PS). lab5_map returned %d "
                    "and the entry is now 0x%lx (was 0x%lx); expected -1 and no change.\n", big.va, r, T[0], saved);
            kprintf("lab5:   hint: if a present entry at level 3 or 2 has PTE_PS, return -1: there is no "
                    "lower table to follow.\n");
            fails++;
        }
        R[3] = 0;
    }
    /* out of memory: no table can be allocated -> -1, nothing else */
    if (!fails) {
        lab5_sandbox_set_pool_limit(lab5_sandbox_pool_used());
        struct mapping oom = { 0x0000010000000000ULL, pages[7], PTE_W };
        int r = map_call(root, &oom, &fails, "out of memory");
        if (r != -2 && r != -1) {
            kprintf("lab5: map: lab5_alloc_table() returned 0 (out of memory) but lab5_map returned %d; "
                    "expected -1\n", r);
            fails++;
        }
        lab5_sandbox_set_pool_limit(LAB5_POOL_MAX);
    }
    /* all mappings still right? then use them for real: load the tables and access memory */
    if (!fails) {
        for (int j = 0; j < nm; j++)
            if (!verify_mapping(root, &m[j], "final check")) { fails++; break; }
    }
    if (!fails) {
        if (memcmp((uint64_t *)phys_to_virt(root) + 256, (uint64_t *)phys_to_virt(vm_kernel_pml4()) + 256, PAGE_SIZE / 2)) {
            kprintf("lab5: map: the kernel half (PML4 entries 256..511) of the scratch tree was changed; "
                    "user addresses must only use entries 0..255.\n");
            fails++;
        } else {
            volatile uint64_t *v0 = (volatile uint64_t *)m[0].va, *v1 = (volatile uint64_t *)(m[1].va + 8),
                              *v2 = (volatile uint64_t *)(m[2].va + 0xFF8);
            uint64_t old = read_cr3(), f = irq_save();
            write_cr3(root);
            *v0 = 0x1111222233334444ULL; *v1 = 0x5555666677778888ULL; *v2 = 0x99990000AAAABBBBULL;
            uint64_t back = *v0 ^ *v1 ^ *v2;
            write_cr3(old);
            irq_restore(f);
            int ok = *(uint64_t *)phys_to_virt(m[0].pa) == 0x1111222233334444ULL &&
                     *((uint64_t *)phys_to_virt(m[1].pa) + 1) == 0x5555666677778888ULL &&
                     *((uint64_t *)phys_to_virt(m[2].pa) + 511) == 0x99990000AAAABBBBULL &&
                     back == (0x1111222233334444ULL ^ 0x5555666677778888ULL ^ 0x99990000AAAABBBBULL);
            if (!ok) { kprintf("lab5: map: writing through the new mappings did not reach the right physical pages\n"); fails++; }
            else kprintf("lab5: map: loaded the new page tables into CR3 and wrote/read 3 pages through them: ok\n");
        }
    }
    lab5_sandbox_end();
    /* kernel-half mappings in a private tree: intermediate entries without PTE_U */
    if (!fails) {
        lab5_sandbox_free_pool();
        lab5_sandbox_begin(LAB5_SB_MAP, root2);
        struct mapping k[] = { { 0xFFFF900000003000ULL, pages[7], PTE_W | NX },
                               { 0xFFFFFFFF80001000ULL, pages[6], PTE_G } };
        for (int i = 0; i < 2 && !fails; i++) {
            int r = map_call(root2, &k[i], &fails, "kernel-half mapping");
            if (r == -2) break;
            if (r != 0) { kprintf("lab5: map: kernel-half lab5_map(0x%lx) returned %d\n", k[i].va, r); fails++; break; }
            if (!verify_mapping(root2, &k[i], "kernel-half mapping")) fails++;
        }
        lab5_sandbox_end();
    }
    if (hidden && !fails) {
        /* va 0 (all indices 0) and a mapping whose flags contain stray address bits */
        lab5_sandbox_free_pool();
        memset(phys_to_virt(root2), 0, PAGE_SIZE);
        lab5_sandbox_begin(LAB5_SB_MAP, root2);
        struct mapping z = { 0, pages[5] | 0x123, PTE_U };
        int r = map_call(root2, &z, &fails, "va 0, unaligned pa");
        struct mapping zz = { 0, pages[5], PTE_U };
        if (r != -2 && (r != 0 || !verify_mapping(root2, &zz, "va 0, pa with low bits set (use pa & PTE_ADDR)"))) fails++;
        lab5_sandbox_end();
    }
out:
    lab5_sandbox_end();
    lab5_sandbox_free_pool();
    for (int i = 0; i < 8; i++) if (pages[i]) pmm_free_page(pages[i]);
    pmm_free_page(root);
    pmm_free_page(root2);
    if (!fails) kprintf("lab5: map%s: all mappings correct\n", hidden ? " (hidden)" : "");
    return fails ? 1 : 0;
}

/* ---- test 7 (stretch): lab5_page_fault on a scratch address space -------------------- */

static uint64_t dirty_page_hint(void) {
    /* Allocate a page, scribble on it, free it: the next allocation is likely to get it back,
     * so a handler that forgets to clear its page is caught. */
    uint64_t p = pmm_alloc_page();
    if (p) { memset(phys_to_virt(p), 0xCC, PAGE_SIZE); pmm_free_page(p); }
    return p;
}

/* A wrong handler may have mapped pages that as_destroy() cannot release (reference count 0
 * or not RAM at all). Repair those leaf entries first so the cleanup cannot panic. */
static void sanitize_leaves(uint64_t table, int level) {
    uint64_t *t = phys_to_virt(table);
    uint64_t limit = pmm_page_limit() * PAGE_SIZE;
    for (int i = 0; i < (level == 4 ? 256 : 512); i++) {
        if (!(t[i] & PTE_P)) continue;
        uint64_t a = t[i] & PTE_ADDR;
        if (a >= limit || ((t[i] & PTE_PS) && level > 1)) { t[i] = 0; continue; }
        if (level == 1) { if (page_ref_get(a) == 0) page_ref_inc(a); }
        else sanitize_leaves(a, level - 1);
    }
}

static int t_fault_unit(void) {
    int fails = 0;
    struct addr_space *as = as_create();
    if (!as) { kprintf("lab5: out of memory\n"); return 1; }
    const uint64_t A = 0x10000000, B = 0x20000000, C = 0x30000000, D = 0x40000000;
    if (vm_map(as, A, 16 * PAGE_SIZE, PROT_READ | PROT_WRITE, VMA_ANON) < 0 ||
        vm_map(as, B, 4 * PAGE_SIZE, PROT_READ, VMA_ANON) < 0 ||
        vm_map(as, C, 2 * PAGE_SIZE, PROT_NONE, VMA_ANON) < 0 ||
        vm_map(as, D, 2 * PAGE_SIZE, PROT_READ | PROT_EXEC, VMA_ANON) < 0) {
        kprintf("lab5: out of memory\n"); as_destroy(as); return 1;
    }
    int nx = pt_nx_bit() != 0;
    struct { uint64_t va; int access; int want_ok; int w, x; const char *what; } cases[] = {
        { A + 0x1234, VM_READ, 1, 1, 0, "read in a read-write region" },
        { A + 5 * PAGE_SIZE + 8, VM_WRITE, 1, 1, 0, "write in a read-write region" },
        { A + 15 * PAGE_SIZE + 0xFFF, VM_WRITE, 1, 1, 0, "write to the last byte of a region" },
        { B + 0x10, VM_READ, 1, 0, 0, "read in a read-only region" },
        { B + PAGE_SIZE, VM_WRITE, 0, 0, 0, "write in a read-only region (must be SIGSEGV)" },
        { C, VM_READ, 0, 0, 0, "read in a PROT_NONE region (must be SIGSEGV)" },
        { A + 2 * PAGE_SIZE, VM_EXEC, 0, 0, 0, "execute in a non-executable region (must be SIGSEGV)" },
        { D + 0x20, VM_EXEC, 1, 0, 1, "execute in an executable region" },
        { 0x50000000, VM_READ, 0, 0, 0, "read outside every region (must be SIGSEGV)" },
        { A + 16 * PAGE_SIZE, VM_WRITE, 0, 0, 0, "write one byte past the end of a region (must be SIGSEGV)" },
        { 0x1000, VM_READ, 0, 0, 0, "read near address 0 (NULL pointer: must be SIGSEGV)" },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0] && !fails; i++) {
        uint64_t rss = as->rss_pages;
        uint64_t dirty = dirty_page_hint();
        int r = lab5_page_fault(as, cases[i].va, cases[i].access);
        struct lab5_result res;
        lab5_ref_translate(as->pml4, cases[i].va, &res, NULL);
        if (cases[i].want_ok) {
            if (r != 0) {
                kprintf("lab5: fault: %s at 0x%lx: lab5_page_fault returned %d, expected 0\n", cases[i].what, cases[i].va, r);
                fails++; break;
            }
            if (res.status != LAB5_MAPPED) {
                kprintf("lab5: fault: %s at 0x%lx: returned 0 but the page is not mapped afterwards\n", cases[i].what, cases[i].va);
                fails++; break;
            }
            uint64_t frame = res.phys & ~0xFFFULL;
            const uint8_t *b = phys_to_virt(frame);
            int nonzero = 0;
            for (int k = 0; k < (int)PAGE_SIZE; k++) if (b[k]) { nonzero = 1; break; }
            if (nonzero) {
                kprintf("lab5: fault: %s: the new page at phys 0x%lx is not all zeroes%s. Clear it with "
                        "memset(phys_to_virt(page), 0, PAGE_SIZE) before mapping it.\n", cases[i].what, frame,
                        frame == dirty ? " (it held old data)" : "");
                fails++; break;
            }
            if (!res.user || res.writable != cases[i].w || (nx && res.executable != cases[i].x)) {
                kprintf("lab5: fault: %s: the page is mapped %s %s %s; expected user %s %s. Map it with "
                        "vm_prot_to_pte(v->prot).\n", cases[i].what, res.user ? "user" : "kernel-only",
                        res.writable ? "writable" : "read-only", res.executable ? "executable" : "no-execute",
                        cases[i].w ? "writable" : "read-only", cases[i].x ? "executable" : "no-execute");
                fails++; break;
            }
            if (page_ref_get(frame) != 1) {
                kprintf("lab5: fault: the new page has reference count %d, expected 1: allocate it with "
                        "lab5_alloc_user_page()\n", page_ref_get(frame));
                fails++; break;
            }
            if (as->rss_pages != rss + 1) {
                kprintf("lab5: fault: as->rss_pages went from %lu to %lu; one new resident page means +1\n",
                        rss, as->rss_pages);
                fails++; break;
            }
        } else {
            if (r != -EFAULT) {
                kprintf("lab5: fault: %s at 0x%lx: lab5_page_fault returned %d, expected -EFAULT (%d)\n",
                        cases[i].what, cases[i].va, r, -EFAULT);
                fails++; break;
            }
            if (res.status == LAB5_MAPPED) {
                kprintf("lab5: fault: %s: returned -EFAULT but mapped a page anyway\n", cases[i].what);
                fails++; break;
            }
        }
    }
    sanitize_leaves(as->pml4, 4);
    as_destroy(as);
    if (!fails) kprintf("lab5: fault: all demand-zero cases correct\n");
    return fails;
}

long lab5_run_test(int test, long arg) {
    (void)arg;
    rng_state = 0x9E3779B97F4A7C15ULL + (uint64_t)test;
    switch (test) {
    case LAB5_T_INDEX: return t_index();
    case LAB5_T_CANONICAL: return t_canonical();
    case LAB5_T_WALK_USER: return t_walk_user();
    case LAB5_T_WALK_KERN: return t_walk_kernel();
    case LAB5_T_WALK_SYNTH: return t_walk_synthetic(0);
    case LAB5_T_MAP: return t_map(0);
    case LAB5_T_FAULT_UNIT: return t_fault_unit();
    case LAB5_T_WALK_HIDDEN: return t_walk_synthetic(1);
    case LAB5_T_MAP_HIDDEN: return t_map(1);
    }
    return -EINVAL;
}
