/* memwatch - physical memory over time: free and used frames, who uses them, page faults.
 *
 *   memwatch [-b] [-p] [-d MS] [-n COUNT] [-t N]
 *
 * Every interval (default 1 s) memwatch reads k36_kinfo(K36_KINFO_VMSTAT) (kernel/mm/
 * vmstat.c) and shows where the machine's page frames are: free, mapped by user programs
 * (and how many of those are shared copy-on-write or MAP_SHARED), page tables, the kernel
 * heap, and the rest of the kernel; plus page faults per second and the processes with
 * the most resident pages.
 *   -b      batch: one line per interval, no screen control (also when output is not a
 *           terminal)
 *   -p      batch: also one line per process each interval
 *   -d MS   interval in milliseconds (default 1000, at least 100)
 *   -n N    stop after N intervals
 *   -t N    the screen shows the N largest processes (default 8)
 * Lecture guide: docs/observe-vm.md. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <k36_kinfo.h>
#include "util.h"

struct vs {
    unsigned long page_size, total, free, user, shared, ptable, kheap_frames, faults, dz, cow, stack;
    unsigned long kheap_bytes, kheap_free;
};
struct pr { int pid; unsigned long rss, pt, vmas, vsz_kb; char name[32]; };

#define MAXP 300
static struct pr procs[MAXP];
static int nprocs;
static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static int read_stats(struct vs *v) {
    char *t = kinfo_text(K36_KINFO_VMSTAT);
    if (!t) return -1;
    memset(v, 0, sizeof *v);
    nprocs = 0;
    char *save, *line;
    for (line = strtok_r(t, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char key[32];
        unsigned long val;
        if (line[0] == '#') continue;
        if (sscanf(line, "%31s %lu", key, &val) == 2 && !(key[0] >= '0' && key[0] <= '9')) {
            if (!strcmp(key, "page_size")) v->page_size = val;
            else if (!strcmp(key, "frames_total")) v->total = val;
            else if (!strcmp(key, "frames_free")) v->free = val;
            else if (!strcmp(key, "frames_user")) v->user = val;
            else if (!strcmp(key, "frames_shared")) v->shared = val;
            else if (!strcmp(key, "frames_pagetable")) v->ptable = val;
            else if (!strcmp(key, "frames_kheap")) v->kheap_frames = val;
            else if (!strcmp(key, "kheap_bytes")) v->kheap_bytes = val;
            else if (!strcmp(key, "kheap_free_bytes")) v->kheap_free = val;
            else if (!strcmp(key, "faults")) v->faults = val;
            else if (!strcmp(key, "demand_zero")) v->dz = val;
            else if (!strcmp(key, "cow")) v->cow = val;
            else if (!strcmp(key, "stack_growth")) v->stack = val;
            continue;
        }
        struct pr *p = &procs[nprocs];
        if (nprocs < MAXP && sscanf(line, "%d %lu %lu %lu %lu %31s", &p->pid, &p->rss, &p->pt, &p->vmas,
                                    &p->vsz_kb, p->name) == 6)
            nprocs++;
    }
    free(t);
    return 0;
}

static int by_rss(const void *a, const void *b) {
    const struct pr *x = a, *y = b;
    return x->rss < y->rss ? 1 : x->rss > y->rss ? -1 : x->pid - y->pid;
}

static unsigned long kib(const struct vs *v, unsigned long frames) { return frames * (v->page_size / 1024); }

static unsigned long other(const struct vs *v) {
    unsigned long used = v->total - v->free, known = v->user + v->ptable + v->kheap_frames;
    return used > known ? used - known : 0;
}

static void bar(const struct vs *v, int width) {
    /* u user, p page tables, k kernel heap, K rest of the kernel, . free */
    struct { unsigned long n; char c; } parts[] = { { v->user, 'u' }, { v->ptable, 'p' },
        { v->kheap_frames, 'k' }, { other(v), 'K' }, { v->free, '.' } };
    int left = width;
    printf("[");
    for (int i = 0; i < 5; i++) {
        int n = (int)((parts[i].n * (unsigned long)width + v->total / 2) / (v->total ? v->total : 1));
        if (parts[i].n && !n) n = 1;
        if (i == 4 || n > left) n = left;
        for (int j = 0; j < n; j++) putchar(parts[i].c);
        left -= n;
    }
    printf("]\n");
}

static void usage(void) {
    fprintf(stderr, "usage: memwatch [-b] [-p] [-d MS] [-n COUNT] [-t N]\n");
    exit(2);
}

int main(int argc, char **argv) {
    int batch = 0, perproc = 0, top = 8, c;
    long interval = 1000, count = 0;
    while ((c = getopt(argc, argv, "bpd:n:t:h")) != -1) {
        switch (c) {
        case 'b': batch = 1; break;
        case 'p': perproc = 1; break;
        case 'd': interval = atol(optarg); if (interval < 100) usage(); break;
        case 'n': count = atol(optarg); if (count < 1) usage(); break;
        case 't': top = atoi(optarg); if (top < 0) usage(); break;
        default: usage();
        }
    }
    if (!isatty(1)) batch = 1;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    struct vs prev, cur;
    if (read_stats(&prev) < 0) {
        if (errno == ENOSYS) fprintf(stderr, "memwatch: needs kern36's k36_kinfo system call\n");
        else fprintf(stderr, "memwatch: k36_kinfo(VMSTAT): %s\n", strerror(errno));
        return 1;
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (batch)
        printf("%7s %9s %9s %8s %8s %9s %10s %8s %7s %6s\n", "TIME_S", "FREE_KIB", "USER_KIB", "SHARED",
               "PT_KIB", "KHEAP_KIB", "KERNEL_KIB", "FAULTS/S", "ZERO/S", "COW/S");
    for (long i = 0; !stop && (!count || i < count); i++) {
        struct timespec d = { interval / 1000, (interval % 1000) * 1000000L };
        if (i) nanosleep(&d, NULL);
        if (stop) break;
        if (read_stats(&cur) < 0) { perror("memwatch: k36_kinfo"); return 1; }
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        long ms = (long)(t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
        /* per second over the last interval (no floating point: see USER_FPU) */
        unsigned long df = cur.faults - prev.faults, dz = cur.dz - prev.dz, dc = cur.cow - prev.cow;
        if (i) { df = df * 1000 / (unsigned long)interval; dz = dz * 1000 / (unsigned long)interval;
                 dc = dc * 1000 / (unsigned long)interval; }
        else df = dz = dc = 0;
        if (batch) {
            printf("%5ld.%01ld %9lu %9lu %8lu %8lu %9lu %10lu %8lu %7lu %6lu\n", ms / 1000, ms % 1000 / 100,
                   kib(&cur, cur.free), kib(&cur, cur.user), cur.shared, kib(&cur, cur.ptable),
                   kib(&cur, cur.kheap_frames), kib(&cur, other(&cur)), df, dz, dc);
            if (perproc) {
                qsort(procs, (size_t)nprocs, sizeof procs[0], by_rss);
                for (int k = 0; k < nprocs; k++)
                    printf("        pid %5d %-16s resident %6lu pages  page tables %4lu  regions %3lu  virtual %lu KiB\n",
                           procs[k].pid, procs[k].name, procs[k].rss, procs[k].pt, procs[k].vmas, procs[k].vsz_kb);
            }
        } else {
            printf("\033[H\033[2J");
            printf("memwatch: physical memory, %lu frames of %lu KiB (%lu MiB); every %ld ms, Ctrl+C quits\n\n",
                   cur.total, cur.page_size / 1024, kib(&cur, cur.total) / 1024, interval);
            bar(&cur, 64);
            printf("  u user programs  %8lu KiB  (%lu frames, %lu of them shared)\n", kib(&cur, cur.user), cur.user,
                   cur.shared);
            printf("  p page tables    %8lu KiB  (%lu frames)\n", kib(&cur, cur.ptable), cur.ptable);
            printf("  k kernel heap    %8lu KiB  (%lu KiB of it free)\n", kib(&cur, cur.kheap_frames),
                   cur.kheap_free / 1024);
            printf("  K rest of kernel %8lu KiB  (code, data, kernel stacks, tables)\n", kib(&cur, other(&cur)));
            printf("  . free           %8lu KiB  (%lu frames)\n\n", kib(&cur, cur.free), cur.free);
            printf("  page faults/s %lu: demand-zero %lu, copy-on-write %lu   (since boot: %lu faults, %lu "
                   "stack growths)\n\n", df, dz, dc, cur.faults, cur.stack);
            qsort(procs, (size_t)nprocs, sizeof procs[0], by_rss);
            printf("  %5s %-16s %9s %9s %7s %11s\n", "PID", "NAME", "RESIDENT", "PT_PAGES", "REGIONS", "VIRTUAL");
            for (int k = 0; k < nprocs && k < top; k++)
                printf("  %5d %-16s %5lu KiB %9lu %7lu %7lu KiB\n", procs[k].pid, procs[k].name,
                       kib(&cur, procs[k].rss), procs[k].pt, procs[k].vmas, procs[k].vsz_kb);
        }
        fflush(stdout);
        prev = cur;
    }
    return 0;
}
