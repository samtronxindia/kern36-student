/* pagewatch - watch paging happen: every page fault, in plain language, as the kernel
 * resolves it (OSTEP chapters 18-23).
 *
 *   pagewatch [-w] [-m] [-v] [-A] [-f] [-s MS] [-S] CMD [ARG...]  run CMD and watch it
 *   pagewatch [options] -p PID                                watch a running process
 *   pagewatch [options] [-a]                                  the whole system (root)
 *
 * For each page fault: which process, which address, which region (code, data, heap,
 * stack, mmap) it fell in, why it faulted (read/write/execute of a page that is not
 * present, or a write to a copy-on-write page), what the kernel did (a new zeroed frame,
 * a copy, the stack grew, SIGSEGV) and which physical frame it used. Also mmap/munmap/
 * brk, fork (pages shared copy-on-write), exec (the new regions), exit (frames freed).
 *   -w  after each fault, the translation of the address level by level (the kernel's
 *       reference walk, the same one vtop prints)
 *   -m  the address-space map: each region, its size, permissions, and how many of its
 *       pages are present; on a terminal it is redrawn as pages arrive
 *   -v  more numbers (page-table entry, resident pages, free frames, TLB invalidations)
 *   -A  also the physical-frame accounting of every operation (K36TR_M_ALLOC)
 *   -f  also the children the command forks (the default for CMD; -f matters for -p)
 * and the options every viewer has (user/lib/watch.h): -s MS slow motion and -S step mode
 * (the kernel really holds the program after each paging event), -o FILE, -d SECONDS, -a
 * whole system, and the keys SPACE, s, +, -, q.
 *
 * Events come from the kernel's trace (user/include/k36_trace.h, kinds 32-41), decoded by
 * user/lib/tracefmt_vm.c. Lecture guide: docs/observe-vm.md. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_trace.h>
#include "tracefmt_vm.h"
#include <stdarg.h>
#include "watch.h"

#define KR_VM (((1ULL << 42) - 1) & ~((1ULL << 32) - 1))   /* kinds 32-41 */
static int opt_walk, opt_map, opt_verbose, opt_alloc;
static int map_tty;                  /* -m on a terminal: redraw in place */

/* Output goes through watch_printf (stdout and the -o file); a FILE is only used for the
 * terminal redraw of -m. */
static void out_printf(FILE *out, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void out_printf(FILE *out, const char *fmt, ...) {
    char buf[2400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (out) fputs(buf, out);
    else watch_printf("%s", buf);
}

/* ---- statistics ------------------------------------------------------------------------ */

struct stats { unsigned long faults, dz, cow_copy, cow_reuse, stack, segv, other, rss, copied; };
static struct stats total;

/* ---- the address-space model behind -m ----------------------------------------------- */

#define MAXPROC 32
#define MAXRGN 64
#define BITMAP_MAX_PAGES (1UL << 21)   /* regions up to 8 GiB keep per-page presence */

struct rgn {
    uint64_t start, end;
    uint32_t prot;
    int kind;                       /* K36TR_RGN_* */
    unsigned long present;
    unsigned char *bits;            /* one bit per page, or NULL (count only) */
};
struct pmodel {
    int pid, used, started;         /* started: CMD mode, the exec has been seen */
    int exited;
    char comm[K36TR_COMM_LEN];
    int n;
    struct rgn r[MAXRGN];
    struct stats st;
};
static struct pmodel procs[MAXPROC];

static struct pmodel *model(int pid, int create) {
    for (int i = 0; i < MAXPROC; i++) if (procs[i].used && procs[i].pid == pid) return &procs[i];
    if (!create) return NULL;
    for (int i = 0; i < MAXPROC; i++)
        if (!procs[i].used) {
            memset(&procs[i], 0, sizeof procs[i]);
            procs[i].used = 1;
            procs[i].pid = pid;
            return &procs[i];
        }
    return NULL;
}

static unsigned long npages(const struct rgn *g) { return (unsigned long)((g->end - g->start) / 4096); }

static void rgn_init(struct rgn *g, uint64_t start, uint64_t end, uint32_t prot, int kind) {
    memset(g, 0, sizeof *g);
    g->start = start; g->end = end; g->prot = prot; g->kind = kind;
    if (npages(g) <= BITMAP_MAX_PAGES) g->bits = calloc((npages(g) + 7) / 8, 1);
}

static int bit(const struct rgn *g, unsigned long i) { return g->bits && (g->bits[i / 8] >> (i % 8)) & 1; }

static void set_present(struct rgn *g, uint64_t addr, int on) {
    unsigned long i = (unsigned long)((addr - g->start) / 4096);
    if (!g->bits) { if (on) g->present++; else if (g->present) g->present--; return; }
    if (bit(g, i) == on) return;
    if (on) { g->bits[i / 8] |= (unsigned char)(1u << (i % 8)); g->present++; }
    else { g->bits[i / 8] &= (unsigned char)~(1u << (i % 8)); g->present--; }
}

static void rgn_free(struct rgn *g) { free(g->bits); g->bits = NULL; }

static void model_clear(struct pmodel *m) {
    for (int i = 0; i < m->n; i++) rgn_free(&m->r[i]);
    m->n = 0;
}

static struct rgn *find(struct pmodel *m, uint64_t addr) {
    for (int i = 0; i < m->n; i++) if (addr >= m->r[i].start && addr < m->r[i].end) return &m->r[i];
    return NULL;
}

static struct rgn *insert(struct pmodel *m, uint64_t start, uint64_t end, uint32_t prot, int kind) {
    if (m->n == MAXRGN) return NULL;
    int i = m->n;
    while (i > 0 && m->r[i - 1].start > start) { m->r[i] = m->r[i - 1]; i--; }
    m->n++;
    rgn_init(&m->r[i], start, end, prot, kind);
    return &m->r[i];
}

/* Split the region containing addr so that a region starts at addr. */
static void split_at(struct pmodel *m, uint64_t addr) {
    struct rgn *g = find(m, addr);
    if (!g || g->start == addr || m->n == MAXRGN) return;
    struct rgn lo, hi;
    rgn_init(&lo, g->start, addr, g->prot, g->kind);
    rgn_init(&hi, addr, g->end, g->prot, g->kind);
    unsigned long nlo = npages(&lo);
    if (g->bits) {
        for (unsigned long i = 0; i < npages(g); i++)
            if (bit(g, i)) set_present(i < nlo ? &lo : &hi, g->start + i * 4096, 1);
    } else {
        lo.present = g->present;     /* positions unknown: keep the count on one side */
    }
    int k = (int)(g - m->r);
    rgn_free(g);
    for (int i = m->n; i > k + 1; i--) m->r[i] = m->r[i - 1];
    m->r[k] = lo;
    m->r[k + 1] = hi;
    m->n++;
}

static void remove_range(struct pmodel *m, uint64_t a, uint64_t b) {
    split_at(m, a);
    split_at(m, b);
    for (int i = 0; i < m->n; ) {
        if (m->r[i].start >= a && m->r[i].end <= b) {
            rgn_free(&m->r[i]);
            memmove(&m->r[i], &m->r[i + 1], (size_t)(m->n - i - 1) * sizeof m->r[0]);
            m->n--;
        } else {
            i++;
        }
    }
}

static void grow_to(struct rgn *g, uint64_t start, uint64_t end) {
    if (start == g->start && end == g->end) return;
    struct rgn n;
    rgn_init(&n, start, end, g->prot, g->kind);
    for (unsigned long i = 0; i < npages(g); i++) {
        uint64_t a = g->start + i * 4096;
        if (bit(g, i) && a >= start && a < end) set_present(&n, a, 1);
    }
    if (!g->bits && !n.bits) n.present = g->present;
    rgn_free(g);
    *g = n;
}

static void print_map(FILE *out, struct pmodel *m) {
    out_printf(out, "address space of %s(%d):\n", m->comm, m->pid);
    for (int i = 0; i < m->n; i++) {
        struct rgn *g = &m->r[i];
        char prot[4], sz[32], bar[64];
        tfvm_prot(prot, g->prot);
        tfvm_size(sz, sizeof sz, g->end - g->start);
        unsigned long np = npages(g), w = np < 40 ? np : 40;
        for (unsigned long c = 0; c < w; c++) {
            unsigned long lo = c * np / w, hi = (c + 1) * np / w, on = 0;
            if (hi == lo) hi = lo + 1;
            if (g->bits) for (unsigned long k = lo; k < hi; k++) on += (unsigned long)bit(g, k);
            else on = g->present * (hi - lo) / (np ? np : 1);
            bar[c] = on == 0 ? '.' : on == hi - lo ? '#' : '+';
        }
        bar[w] = 0;
        out_printf(out, "  %012llx-%012llx %-6s %s %9s [%s] %lu/%lu\n", (unsigned long long)g->start,
                (unsigned long long)g->end, tfvm_region_name(g->kind), prot, sz, bar, g->present, np);
    }
}

/* resident: the process's resident pages after its last fault (-1: a total, not shown) */
static void stats_line(FILE *out, const char *who, const struct stats *s, int resident) {
    out_printf(out, "%s: %lu faults (%lu demand-zero, %lu copy-on-write copies, %lu reused, %lu stack "
                 "growth, %lu SIGSEGV/EFAULT, %lu other); ", who, s->faults, s->dz, s->cow_copy,
            s->cow_reuse, s->stack, s->segv, s->other);
    if (resident) out_printf(out, "resident %lu pages; ", s->rss);
    out_printf(out, "%lu frames copied\n", s->copied);
}

/* ---- -m on a terminal: redraw the screen with the map, the summary, the last lines ---- */

#define LOGN 12
static char logbuf[LOGN][200];
static int logpos, last_pid;

static void redraw(void) {
    printf("\033[H\033[2J");
    struct pmodel *m = model(last_pid, 0);
    if (m) print_map(stdout, m);
    stats_line(stdout, "\nso far", &total, 0);
    printf("\n");
    for (int i = 0; i < LOGN; i++) {
        const char *l = logbuf[(logpos + i) % LOGN];
        if (*l) printf("%s\n", l);
    }
    fflush(stdout);
}

/* ---- events --------------------------------------------------------------------------- */

static void emit_line(const struct k36_trace_event *e, const char *text) {
    char line[1600];
    uint64_t t = watch_time_ns(e);      /* the program's time: holds taken out */
    snprintf(line, sizeof line, "[%4llu.%03llu] %s(%d)  %s", (unsigned long long)(t / 1000000000ULL),
             (unsigned long long)(t / 1000000ULL % 1000), e->comm, e->pid, text);
    if (map_tty) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        snprintf(logbuf[logpos], sizeof logbuf[0], "%s", line);
        logpos = (logpos + 1) % LOGN;
    } else {
        watch_printf("%s\n", line);
    }
}

static void count_fault(struct stats *s, const struct k36tr_vm_fault *f) {
    s->faults++;
    s->rss = f->rss;
    if (f->flags & K36TR_PFF_STACK_GREW) s->stack++;
    switch (f->outcome) {
    case K36TR_PF_DEMAND_ZERO: case K36TR_PF_LAB: s->dz++; break;
    case K36TR_PF_COW_COPY: s->cow_copy++; s->copied++; break;
    case K36TR_PF_COW_REUSE: s->cow_reuse++; break;
    case K36TR_PF_SEGV_UNMAPPED: case K36TR_PF_SEGV_PROT: case K36TR_PF_LAB_REFUSED: s->segv++; break;
    default: s->other++;
    }
}

static void model_fault(struct pmodel *m, const struct k36tr_vm_fault *f) {
    if (f->region == K36TR_RGN_NONE) return;
    struct rgn *g = find(m, f->addr);
    if (!g) g = find(m, f->vma_end - 1);
    if (g && (g->start != f->vma_start || g->end != f->vma_end)) grow_to(g, f->vma_start, f->vma_end);
    if (!g) g = insert(m, f->vma_start, f->vma_end, f->vma_prot, f->region);
    if (g && (f->outcome == K36TR_PF_DEMAND_ZERO || f->outcome == K36TR_PF_LAB))
        set_present(g, f->addr & ~4095ULL, 1);
}

static void model_map(struct pmodel *m, const struct k36tr_vm_map *x) {
    if (x->ret < 0) return;
    uint64_t len = (x->len + 4095) & ~4095ULL;
    switch (x->op) {
    case K36TR_MAP_MMAP: {
        remove_range(m, x->vma_start, x->vma_end);      /* MAP_FIXED replaces */
        int shared = (x->flags & 3) != 2;
        struct rgn *g = insert(m, x->vma_start, x->vma_end, x->prot, shared ? K36TR_RGN_SHARED : K36TR_RGN_MMAP);
        if (g && shared) for (uint64_t a = g->start; a < g->end; a += 4096) set_present(g, a, 1);
        break;
    }
    case K36TR_MAP_MUNMAP: remove_range(m, x->addr, x->addr + len); break;
    case K36TR_MAP_MPROTECT:
        split_at(m, x->addr);
        split_at(m, x->addr + len);
        for (int i = 0; i < m->n; i++)
            if (m->r[i].start >= x->addr && m->r[i].end <= x->addr + len) m->r[i].prot = x->prot;
        break;
    case K36TR_MAP_DONTNEED:
        for (uint64_t a = x->addr; a < x->addr + len; a += 4096) {
            struct rgn *g = find(m, a);
            if (g) set_present(g, a, 0);
        }
        break;
    case K36TR_MAP_BRK: {
        uint64_t old_end = (x->old_brk + 4095) & ~4095ULL, new_end = (x->new_brk + 4095) & ~4095ULL;
        if (new_end > old_end) {
            struct rgn *g = old_end ? find(m, old_end - 1) : NULL;
            if (g && g->kind == K36TR_RGN_HEAP) grow_to(g, g->start, new_end);
            else insert(m, old_end, new_end, 3, K36TR_RGN_HEAP);
        } else if (new_end < old_end) {
            remove_range(m, new_end, old_end);
        }
        break;
    }
    }
}

static void model_region(struct pmodel *m, const struct k36tr_vm_region *r, const char *comm) {
    if (r->index == 0) model_clear(m);
    snprintf(m->comm, sizeof m->comm, "%s", comm);
    struct rgn *g = insert(m, r->start, r->end, r->prot, r->region);
    if (!g) return;
    /* Only the count is known. At exec the present pages are the file's (from the start of
     * an image region) and the initial stack (at its top), so fill them in that way. */
    unsigned long np = npages(g);
    for (unsigned long k = 0; k < r->present && k < np; k++) {
        unsigned long i = r->region == K36TR_RGN_STACK ? np - 1 - k : k;
        set_present(g, g->start + i * 4096, 1);
    }
}

static int show(const struct k36_trace_event *e, void *ctx) {
    (void)ctx;
    char text[1500];
    struct pmodel *m = NULL;
    int cmd_child = watch_cmd_pid();      /* CMD mode: events before its exec are pagewatch's own */
    if (cmd_child && e->pid == cmd_child) {
        m = model(e->pid, 1);
        if (m && !m->started) {
            if (e->kind != K36TR_EV_VM_EXEC) return 0;   /* still pagewatch's copy before exec */
            m->started = 1;
        }
    }
    if (e->kind == K36TR_EV_EXIT) {
        m = model(e->pid, 0);
        if (!m) return 0;
        m->exited = 1;
        if (opt_map && !map_tty && m->n) print_map(NULL, m);
        char who[64];
        snprintf(who, sizeof who, "%s(%d) exited", e->comm, e->pid);
        if (!map_tty) stats_line(NULL, who, &m->st, 1);
        return 0;
    }
    if (e->kind < 32 || e->kind > 47) return 0;
    m = model(e->pid, 1);
    if (m && !m->comm[0]) snprintf(m->comm, sizeof m->comm, "%s", e->comm);
    last_pid = e->pid;
    switch (e->kind) {
    case K36TR_EV_VM_FAULT: {
        const struct k36tr_vm_fault *f = &e->u.vm_fault;
        count_fault(&total, f);
        if (m) { count_fault(&m->st, f); model_fault(m, f); }
        char head[24];
        snprintf(head, sizeof head, "#%lu ", m ? m->st.faults : total.faults);
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        char line[1600];
        snprintf(line, sizeof line, "%s%s", head, text);
        emit_line(e, line);
        break;
    }
    case K36TR_EV_VM_WALK:
        if (!opt_walk) return 0;
        tracefmt_vm(e, text, sizeof text, 1);
        if (map_tty) { emit_line(e, text); break; }
        watch_printf("%s\n", text);
        break;
    case K36TR_EV_VM_REGION:
        if (m) model_region(m, &e->u.vm_region, e->comm);
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        if (map_tty) { emit_line(e, text); break; }
        watch_printf("             %s\n", text);
        break;
    case K36TR_EV_VM_TLB:
        if (!opt_verbose) return 0;
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        emit_line(e, text);
        break;
    case K36TR_EV_VM_FRAMES:
        if (!opt_alloc) return 0;
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        emit_line(e, text);
        break;
    case K36TR_EV_VM_FORK: {
        if (m) {
            struct pmodel *c = model(e->u.vm_fork.child_pid, 1);
            if (c) {
                c->n = 0;
                for (int i = 0; i < m->n; i++) {
                    struct rgn *g = insert(c, m->r[i].start, m->r[i].end, m->r[i].prot, m->r[i].kind);
                    if (!g) break;
                    for (unsigned long k = 0; k < npages(&m->r[i]); k++)
                        if (bit(&m->r[i], k)) set_present(g, m->r[i].start + k * 4096, 1);
                    if (!m->r[i].bits) g->present = m->r[i].present;
                }
                snprintf(c->comm, sizeof c->comm, "%s", e->comm);
                c->started = 1;
            }
        }
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        emit_line(e, text);
        break;
    }
    case K36TR_EV_VM_MAP:
        if (m) model_map(m, &e->u.vm_map);
        if (e->u.vm_map.op == K36TR_MAP_BRK && e->u.vm_map.new_brk == e->u.vm_map.old_brk && !opt_verbose)
            return 0;                     /* brk(0): "where does the heap end?" */
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        emit_line(e, text);
        break;
    case K36TR_EV_VM_EXEC:
        if (m) { model_clear(m); snprintf(m->comm, sizeof m->comm, "%s", e->comm); }
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        emit_line(e, text);
        break;
    default:
        tracefmt_vm(e, text, sizeof text, opt_verbose);
        emit_line(e, text);
        if (e->kind == K36TR_EV_VM_RELEASE && e->u.vm_release.why == K36TR_REL_EXIT && m && m->exited &&
            !map_tty) {
            model_clear(m);           /* its summary is printed: make room (system-wide) */
            if (e->pid != cmd_child) m->used = 0;   /* (the command's slot stays "started") */
        }
    }
    if (map_tty) redraw();
    return 0;
}

static int f_given;

static int own_opt(int c, const char *arg, void *ctx) {
    (void)arg; (void)ctx;
    switch (c) {
    case 'w': opt_walk = 1; return 0;
    case 'm': opt_map = 1; return 0;
    case 'A': opt_alloc = 1; return 0;
    case 'f': f_given = 1; return 0;
    }
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: pagewatch [-wmAf] [-v] [-s MS] [-S] [-o FILE] [-d SECONDS] [-p PID | -a | CMD [ARG...]]\n"
                    "  -w translation after each fault  -m address-space map  -A frame accounting\n"
                    "  -f also the children of a -p process\n");
    watch_usage();
    exit(2);
}

int main(int argc, char **argv) {
    struct watch_opts o;
    watch_init(&o, "pagewatch", K36TR_M_VM | K36TR_M_EXIT);
    o.no_cmd_ok = 1;                          /* no CMD, no -p: the whole system */
    if (watch_getopt(&o, argc, argv, "wmAf", own_opt, NULL) < 0) usage();
    opt_verbose = o.verbose;
    if (opt_alloc) o.mask |= K36TR_M_ALLOC;
    if (o.pid && !f_given) o.follow = 0;      /* -p: its children only with -f */
    o.pace_kinds = KR_VM;                     /* paged events: kinds 32-41 */
    map_tty = opt_map && isatty(1);
    int rc = watch_run(&o, show, NULL);
    if (map_tty) redraw();
    else if (opt_map)
        for (int i = 0; i < MAXPROC; i++)
            if (procs[i].used && !procs[i].exited && procs[i].n) print_map(NULL, &procs[i]);
    stats_line(NULL, "pagewatch", &total, 0);
    return rc;
}
