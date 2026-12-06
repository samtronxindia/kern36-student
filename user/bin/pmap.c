/* pmap - the memory map of a process: its regions, their sizes and permissions.
 *
 *   pmap [-x] [-q] PID...
 *
 * One line per region (VMA) of the address space, lowest address first, in the format of
 * Linux's pmap: address, size in KiB, permissions, what the region is. -x adds how much of
 * each region is resident (has page frames now) and how much of that is shared with another
 * address space. The kernel answers from its region list and page tables
 * (k36_kinfo(K36_KINFO_VMAS), kernel/mm/vmstat.c); nothing is traced, so pmap works on any
 * running process at any time. See also pagewatch -m (the map changing live), ptdump (the
 * page tables behind it) and vtop (one address translated). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <k36.h>
#include <k36_kinfo.h>

static int opt_x, opt_q;

static int show(int pid) {
    static char buf[256 * 1024];
    long n = syscall(SYS_k36_kinfo, (long)K36_KINFO_VMAS, buf, (long)sizeof buf, (long)pid);
    if (n < 0) {
        if (errno == ESRCH)
            fprintf(stderr, "pmap: %d: no such process, or it has no memory of its own (a kernel thread or a zombie)\n", pid);
        else fprintf(stderr, "pmap: %d: %s\n", pid, strerror(errno));
        return 1;
    }
    char *line = buf, *nl, name[64] = "?";
    unsigned long rss = 0, pt = 0, brk0 = 0, brk1 = 0;
    int rpid = pid;
    if ((nl = strchr(line, '\n'))) {
        *nl = 0;
        sscanf(line, "pid %d rss_pages %lu pt_pages %lu brk_start %lx brk %lx name %63s", &rpid, &rss, &pt, &brk0, &brk1, name);
        line = nl + 1;
    }
    printf("%d:   %s\n", rpid, name);
    if (opt_x && !opt_q)
        printf("%-16s %7s %7s %7s %-5s %s\n", "Address", "Kbytes", "RSS", "Shared", "Mode", "Mapping");
    unsigned long tk = 0, tr = 0, ts = 0;
    int regions = 0;
    for (; *line; line = nl + 1) {
        if (!(nl = strchr(line, '\n'))) break;
        *nl = 0;
        if (*line == '#') continue;
        unsigned long start, end, present, shared;
        char prot[8], kind[16], what[96];
        if (sscanf(line, "%lx %lx %7s %15s %lu %lu", &start, &end, prot, kind, &present, &shared) != 6) continue;
        unsigned long kb = (end - start) / 1024;
        int sh = !strcmp(kind, "shared");
        if (!strcmp(kind, "image"))
            snprintf(what, sizeof what, "%s (%s)", name, prot[2] == 'x' ? "code" : prot[1] == 'w' ? "data and bss" : "read-only data");
        else if (!strcmp(kind, "heap")) strcpy(what, "[ heap ]");
        else if (!strcmp(kind, "stack")) strcpy(what, "[ stack ]");
        else if (sh) strcpy(what, "[ anon, shared ]");
        else if (!strcmp(prot, "---")) strcpy(what, "[ anon, no access ]");
        else strcpy(what, "[ anon ]");
        if (opt_x)
            printf("%016lx %7lu %7lu %7lu %s%c- %s\n", start, kb, present * 4, shared * 4, prot, sh ? 's' : '-', what);
        else
            printf("%016lx %6luK %s%c- %s\n", start, kb, prot, sh ? 's' : '-', what);
        tk += kb; tr += present * 4; ts += shared * 4;
        regions++;
    }
    if (opt_q) return 0;
    if (opt_x) {
        printf("---------------- ------- ------- -------\n");
        printf("%-16s %7lu %7lu %7lu\n", "total kB", tk, tr, ts);
        printf("%d regions; %lu KiB of page tables map them; heap (brk) %lx-%lx\n", regions, pt * 4, brk0, brk1);
    } else {
        printf(" total %16luK\n", tk);
    }
    (void)rss;
    return 0;
}

int main(int argc, char **argv) {
    int i = 1, rc = 0, shown = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'x') opt_x = 1;
            else if (*o == 'q') opt_q = 1;
            else { fprintf(stderr, "pmap: unknown option -%c\nusage: pmap [-x] [-q] PID...\n", *o); return 2; }
        }
    }
    for (; i < argc; i++) {
        char *e;
        long pid = strtol(argv[i], &e, 10);
        if (*e || pid <= 0) { fprintf(stderr, "pmap: %s: not a process ID\n", argv[i]); rc = 1; continue; }
        if (shown++) putchar('\n');
        fflush(stdout);
        rc |= show((int)pid);
    }
    if (!shown && !rc) { fprintf(stderr, "usage: pmap [-x] [-q] PID...\n  e.g. pmap $$   (the shell itself), pmap -x $$\n"); return 2; }
    return rc;
}
