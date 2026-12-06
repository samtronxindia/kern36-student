/* k36_kinfo(K36_KINFO_VMSTAT): physical and virtual memory in numbers, for memwatch(1).
 *
 * Text, one "key value" line each, then one line per process (format in
 * kernel/include/kernel/kinfo.h). Everything is read on request from what the memory
 * manager keeps anyway: the pmm's free count, the page reference counts (vm.c), the
 * page-table trees (counted, vm_pt_pages), the kernel heap's arena. Nothing here runs
 * unless somebody asks. */
#include <kernel/io.h>
#include <kernel/kinfo.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/vm.h>
#include <stdarg.h>
#include "../labs/labs_internal.h"   /* vm_stats (k36_vmstat counters) */

struct vtext { char *buf; size_t len, cap; int oom; };

static void vprintf_(struct vtext *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void vprintf_(struct vtext *t, const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0 || t->oom) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        while (nc < t->len + (size_t)n + 1) nc *= 2;
        char *nb = kmalloc(nc);
        if (!nb) { t->oom = 1; return; }
        if (t->buf) { memcpy(nb, t->buf, t->len); kfree(t->buf); }
        t->buf = nb;
        t->cap = nc;
    }
    memcpy(t->buf + t->len, line, (size_t)n);
    t->len += (size_t)n;
    t->buf[t->len] = 0;
}

char *vm_kinfo_text(size_t *len) {
    struct vtext t = { 0, 0, 0, 0 };
    uint64_t pt_total = 0, rss_total = 0;
    int nproc = 0;
    for (int k = 0; k < NPROC; k++) {
        struct proc *p = proc_table[k];
        if (!p || !p->as || p != p->leader || p->state == P_UNUSED || p->state == P_EMBRYO ||
            p->state == P_DEAD) continue;           /* threads share their leader's */
        pt_total += vm_pt_pages(p->as);
        rss_total += p->as->rss_pages;
        nproc++;
    }
    uint64_t arena = 0, hfree = 0;
    heap_stats(&arena, &hfree);
    vprintf_(&t, "page_size %lu\nframes_total %lu\nframes_free %lu\nframes_user %lu\n"
                 "frames_shared %lu\nframes_pagetable %lu\nframes_kheap %lu\n",
             (uint64_t)PAGE_SIZE, (uint64_t)(pmm_total_bytes() / PAGE_SIZE),
             (uint64_t)(pmm_free_bytes() / PAGE_SIZE), vm_user_frames, vm_shared_frames(), pt_total,
             (uint64_t)(arena / PAGE_SIZE));
    vprintf_(&t, "kheap_bytes %lu\nkheap_free_bytes %lu\nrss_pages_sum %lu\nprocesses %d\n",
             arena, hfree, rss_total, nproc);
    vprintf_(&t, "faults %lu\ndemand_zero %lu\ncow %lu\nstack_growth %lu\nframes_freed %lu\n"
                 "invlpg %lu\n", vm_stats.faults, vm_stats.demand_zero, vm_stats.cow,
             vm_stats.stack_growth, vm_frames_freed, vm_invlpg_count);
    vprintf_(&t, "# PID RSS_PAGES PT_PAGES VMAS VSZ_KB NAME\n");
    for (int k = 0; k < NPROC; k++) {
        struct proc *p = proc_table[k];
        if (!p || !p->as || p != p->leader || p->state == P_UNUSED || p->state == P_EMBRYO ||
            p->state == P_DEAD) continue;
        vprintf_(&t, "%d %lu %lu %d %lu %s\n", p->pid, p->as->rss_pages, vm_pt_pages(p->as),
                 p->as->nvmas, vm_bytes(p->as) / 1024, p->name[0] ? p->name : "-");
    }
    if (t.oom || !t.buf) { kfree(t.buf); *len = 0; return NULL; }
    *len = t.len;
    return t.buf;
}
