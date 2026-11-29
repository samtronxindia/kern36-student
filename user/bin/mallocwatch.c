/* mallocwatch - watch the C library's malloc and free at work (OSTEP chapter 17,
 * "Free-Space Management"): the heap drawn as a row of blocks after every call, with
 * splitting, coalescing, the free list in order, heap growth and a fragmentation figure.
 *
 *   mallocwatch [-v] [-s MS] [-S] [-w WIDTH] CMD [ARG...]
 *
 * How: mallocwatch makes a pipe, starts CMD with MALLOC_TRACE=<the pipe's write end> in
 * its environment and reads the records kern36's malloc (user/libc/malloc.c) then writes
 * after every malloc, free and realloc. Without that variable malloc writes nothing (the
 * cost is one test per call). Works only for programs linked with kern36's C library
 * (every program in /bin, and programs built with cc on kern36).
 *   -s MS   wait MS milliseconds after each call shown (the program waits too, as soon as
 *           the pipe is full)
 *   -S      step: wait for ENTER (read from /dev/tty) after each call
 *   -v      list every block with its address and size
 *   -w W    width of the heap row in characters (default 64)
 * Lecture guide: docs/observe-vm.md. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

static int opt_v, opt_step, width = 64, slow_ms;
static FILE *tty;

/* ---- names for allocated blocks: A, B, C ... in order of allocation ------------------- */
#define MAXNAMES 2048
static struct { unsigned long addr; char name; } names[MAXNAMES];
static int nnames, next_name;

static char name_of(unsigned long payload) {
    for (int i = 0; i < nnames; i++) if (names[i].addr == payload) return names[i].name;
    return '?';
}

static char assign(unsigned long payload) {
    static const char pool[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    char c = pool[next_name++ % (int)(sizeof pool - 1)];
    for (int i = 0; i < nnames; i++) if (names[i].addr == payload) { names[i].name = c; return c; }
    if (nnames < MAXNAMES) { names[nnames].addr = payload; names[nnames].name = c; nnames++; }
    return c;
}

static void forget(unsigned long payload) {
    for (int i = 0; i < nnames; i++)
        if (names[i].addr == payload) { names[i] = names[--nnames]; return; }
}

/* ---- one record ------------------------------------------------------------------------ */
#define MAXLINES 64
static char evs[MAXLINES][200];
static int nev;
static char opline[200];
static char heaplines[8][16384];
static int nheap;
static char listline[16384];
static unsigned long mm_bytes, mm_count;
static int main_pid;

static void human(char *b, size_t cap, unsigned long n) {
    if (n >= 10 * 1024 && n % 1024 == 0) snprintf(b, cap, "%lu KiB", n / 1024);
    else snprintf(b, cap, "%lu bytes", n);
}

static void describe_event(const char *e) {
    char w[16], side[8];
    unsigned long a, b, c, d;
    char s1[32], s2[32];
    if (sscanf(e, "ev split %lx %lu %lu %lu", &a, &b, &c, &d) == 4) {
        printf("    split: a free block of %lu bytes -> %lu used + %lu still free\n", b, c, d);
    } else if (sscanf(e, "ev coalesce %7s %lx %lu", side, &a, &b) == 3) {
        const char *how = !strcmp(side, "both") ? "with the free blocks on BOTH sides"
                        : !strcmp(side, "next") ? "with the free block AFTER it"
                        : "with the free block BEFORE it";
        printf("    coalesce: merged %s -> one free block of %lu bytes\n", how, b);
    } else if (sscanf(e, "ev grow brk %lu %lx", &a, &b) == 2) {
        human(s1, sizeof s1, a);
        printf("    the heap was too small: sbrk grew it by %s (the program break moved from 0x%lx)\n", s1, b);
    } else if (sscanf(e, "ev arena %15s %lu %lx", w, &a, &b) == 3) {
        human(s1, sizeof s1, a);
        printf("    new arena of %s from %s at 0x%lx\n", s1, !strcmp(w, "brk") ? "sbrk (the heap)" : "mmap", b);
    } else if (sscanf(e, "ev big %15s %lu %lx", w, &a, &b) == 3) {
        human(s2, sizeof s2, a);
        if (!strcmp(w, "mmap")) printf("    a big request: its own mmap of %s at 0x%lx, outside the heap\n", s2, b);
        else printf("    its own mapping of %s at 0x%lx goes back to the kernel (munmap)\n", s2, b);
    } else {
        printf("    %s\n", e);
    }
}

struct blk { char kind; unsigned long size, addr; };

static void draw(void) {
    unsigned long total_free = 0, largest = 0, nfree = 0, used = 0;
    for (int h = 0; h < nheap; h++) {
        int a;
        unsigned long start, end;
        int off = 0;
        if (sscanf(heaplines[h], "heap %d %lx %lx%n", &a, &start, &end, &off) < 3) continue;
        static struct blk blocks[600];
        int nb = 0;
        unsigned long at = ((start + 15) & ~15UL) + 8 + 16;  /* after the 16-byte prologue */
        const char *p = heaplines[h] + off;
        char kind;
        unsigned long size;
        int k;
        while (nb < 600 && sscanf(p, " %c%lu%n", &kind, &size, &k) == 2) {
            blocks[nb].kind = kind; blocks[nb].size = size; blocks[nb].addr = at + 8; nb++;
            at += size;
            p += k;
        }
        unsigned long span = end - start;
        char row[1024];
        int len = 0;
        for (int i = 0; i < nb && len < (int)sizeof row - 2; i++) {
            int c = (int)((blocks[i].size * (unsigned long)width + span / 2) / span);
            if (c < 1) c = 1;
            char ch = blocks[i].kind == 'f' ? '.' : name_of(blocks[i].addr);
            for (int j = 0; j < c && len < (int)sizeof row - 2; j++) row[len++] = ch;
            if (blocks[i].kind == 'f') {
                total_free += blocks[i].size;
                nfree++;
                if (blocks[i].size > largest) largest = blocks[i].size;
            } else {
                used += blocks[i].size;
            }
        }
        row[len] = 0;
        char sz[32];
        human(sz, sizeof sz, span);
        printf("  heap |%s| %s at 0x%lx\n", row, sz, start);
        printf("  blocks:");
        for (int i = 0; i < nb; i++) {
            if (i == 24 && !opt_v) { printf(" ... (%d blocks)", nb); break; }
            if (blocks[i].kind == 'f') printf(" .%lu", blocks[i].size);
            else printf(" %c%lu", name_of(blocks[i].addr), blocks[i].size);
            if (opt_v) printf("@0x%lx", blocks[i].addr);
        }
        printf("\n");
    }
    /* the free list, in list order */
    printf("  free list:");
    const char *p = listline + 4;
    unsigned long addr, size;
    int k, n = 0;
    while (sscanf(p, " %lx:%lu%n", &addr, &size, &k) == 2) {
        if (n == 12 && !opt_v) { printf(" -> ..."); break; }
        printf("%s %lu", n ? " ->" : "", size);
        if (opt_v) printf("@0x%lx", addr);
        p += k;
        n++;
    }
    printf(n ? "\n" : " (empty)\n");
    printf("  in use %lu bytes; free %lu bytes in %lu block%s, largest %lu", used, total_free, nfree,
           nfree == 1 ? "" : "s", largest);
    if (total_free)
        printf("; fragmentation %lu%% (1 - largest free / all free)\n",
               (100 * (total_free - largest) + total_free / 2) / total_free);
    else
        printf("\n");
    if (mm_count) printf("  outside the heap: %lu big block%s, %lu bytes mmapped\n", mm_count, mm_count == 1 ? "" : "s", mm_bytes);
}

static void show_record(void) {
    int pid;
    unsigned long n, a, b, c;
    char op[16];
    if (sscanf(opline, "op %d %15s", &pid, op) != 2) return;
    if (!main_pid) main_pid = pid;
    const char *who = "";
    char whob[32];
    if (pid != main_pid) { snprintf(whob, sizeof whob, "[pid %d] ", pid); who = whob; }
    const char *args = strstr(opline, op) + strlen(op);
    if (!strcmp(op, "malloc") && sscanf(args, " %lu %lx %lu", &n, &a, &b) == 3) {
        if (!a) printf("%smalloc(%lu) = NULL: no memory\n", who, n);
        else {
            char nm = b >= 128 * 1024 ? '*' : assign(a);
            if (nm == '*') printf("%smalloc(%lu) = 0x%lx: big block of %lu bytes\n", who, n, a, b);
            else printf("%smalloc(%lu) = 0x%lx  [%c]: block of %lu bytes (%lu asked + 16 header/footer + %lu "
                        "padding)\n", who, n, a, nm, b, n, b >= n + 16 ? b - n - 16 : 0);
        }
    } else if (!strcmp(op, "free") && sscanf(args, " %lx %lu", &a, &b) == 2) {
        char nm = name_of(a);
        printf("%sfree(0x%lx)  [%c]: its block of %lu bytes is free again\n", who, a, nm, b);
        forget(a);
    } else if (!strcmp(op, "realloc") && sscanf(args, " %lx %lu %lx %lu", &a, &n, &c, &b) == 4) {
        char old = name_of(a);
        if (c == a) printf("%srealloc(0x%lx [%c], %lu) = the same block, now %lu bytes\n", who, a, old, n, b);
        else {
            forget(a);
            char nm = c ? assign(c) : '-';
            printf("%srealloc(0x%lx [%c], %lu) = 0x%lx [%c]: moved, block of %lu bytes\n", who, a, old, n, c, nm, b);
        }
    } else {
        printf("%s%s\n", who, opline);
    }
    for (int i = 0; i < nev; i++) describe_event(evs[i]);
    draw();
    printf("\n");
    fflush(stdout);
    if (opt_step && tty) {
        fprintf(stderr, "-- ENTER: next call --");
        char line[64];
        if (!fgets(line, sizeof line, tty)) opt_step = 0;
    } else if (slow_ms > 0) {
        struct timespec d = { slow_ms / 1000, (long)(slow_ms % 1000) * 1000000L };
        nanosleep(&d, NULL);
    }
}

static void strip(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0; }

static void usage(void) {
    fprintf(stderr, "usage: mallocwatch [-v] [-s MS] [-S] [-w WIDTH] CMD [ARG...]\n");
    exit(2);
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "+vs:Sw:h")) != -1) {
        switch (c) {
        case 'v': opt_v = 1; break;
        case 's': slow_ms = atoi(optarg); break;
        case 'S': opt_step = 1; break;
        case 'w': width = atoi(optarg); if (width < 8 || width > 200) usage(); break;
        default: usage();
        }
    }
    if (optind >= argc) usage();
    if (opt_step && !(tty = fopen("/dev/tty", "r"))) { fprintf(stderr, "mallocwatch: -S needs /dev/tty\n"); return 1; }
    int fds[2];
    if (pipe(fds) < 0) { perror("mallocwatch: pipe"); return 1; }
    fflush(NULL);
    int child = fork();
    if (child < 0) { perror("mallocwatch: fork"); return 1; }
    if (child == 0) {
        close(fds[0]);
        char v[16];
        snprintf(v, sizeof v, "%d", fds[1]);
        setenv("MALLOC_TRACE", v, 1);
        execvp(argv[optind], argv + optind);
        fprintf(stderr, "mallocwatch: %s: %s\n", argv[optind], strerror(errno));
        _exit(127);
    }
    close(fds[1]);
    signal(SIGINT, SIG_IGN);
    FILE *in = fdopen(fds[0], "r");
    static char line[16384];
    unsigned long records = 0;
    while (in && fgets(line, sizeof line, in)) {
        strip(line);
        if (!strncmp(line, "ev ", 3)) { if (nev < MAXLINES) snprintf(evs[nev++], sizeof evs[0], "%s", line); }
        else if (!strncmp(line, "op ", 3)) snprintf(opline, sizeof opline, "%s", line);
        else if (!strncmp(line, "heap ", 5)) { if (nheap < 8) snprintf(heaplines[nheap++], sizeof heaplines[0], "%s", line); }
        else if (!strncmp(line, "list", 4)) snprintf(listline, sizeof listline, "%s", line);
        else if (sscanf(line, "mmapped %lu %lu", &mm_bytes, &mm_count) == 2) ;
        else if (!strcmp(line, "end")) {
            show_record();
            records++;
            nev = nheap = 0;
            opline[0] = listline[0] = 0;
        }
    }
    int st = 0;
    waitpid(child, &st, 0);
    printf("mallocwatch: %lu calls traced; %s exited with %d\n", records, argv[optind],
           WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
    if (!records)
        printf("mallocwatch: no records: %s did not call malloc, or is not linked with kern36's C library\n",
               argv[optind]);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
