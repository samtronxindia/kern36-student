/* ptdump - list what a process's page tables map (lab 5).
 *
 *   ptdump [-k] [PID]     PID 0 or none = ptdump itself; -k adds the kernel half
 *
 * One line per run of pages with consecutive virtual AND physical addresses and the same
 * flags: virtual range, physical start, page size, flags of the leaf entries. Compare with
 * the regions (VMAs) the process is allowed to use: pages appear only after first touch. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "../../kernel/include/kernel/uapi_labs.h"

int main(int argc, char **argv) {
    int kernel = 0, pid = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-k")) kernel = 1;
        else if (argv[i][0] >= '0' && argv[i][0] <= '9') pid = atoi(argv[i]);
        else { fprintf(stderr, "usage: ptdump [-k] [PID]\n"); return 2; }
    }
    static struct k36_ptrange r[4096];
    for (int half = 0; half <= kernel; half++) {
        long n = syscall(K36_SYS_PTDUMP, pid | (half ? K36_PTDUMP_KERNEL : 0), r, 4096L);
        if (n < 0) { fprintf(stderr, "ptdump: k36_ptdump failed (%ld)\n", n); return 1; }
        printf("%s half of %s %d: %ld range(s)%s\n", half ? "kernel" : "user", pid ? "process" : "ptdump itself, pid", pid ? pid : (int)getpid(), n,
               n > 4096 ? " (first 4096 shown)" : "");
        printf("%-18s %-18s %-12s %-6s %8s  %s\n", "VIRTUAL START", "VIRTUAL END", "PHYSICAL", "PAGES",
               "COUNT", "FLAGS");
        for (long i = 0; i < n && i < 4096; i++) {
            uint64_t size = r[i].level == 1 ? 4096 : r[i].level == 2 ? (2ULL << 20) : (1ULL << 30);
            char f[32] = "";
            strcat(f, (r[i].flags & 2) ? "W" : "-");
            strcat(f, (r[i].flags & 4) ? "U" : "-");
            strcat(f, (r[i].flags & (1ULL << 63)) ? " NX" : "   ");
            if (r[i].flags & 0x100) strcat(f, " G");
            if (r[i].flags & 0x200) strcat(f, " shared");
            printf("%016llx-%016llx %012llx %-6s %8llu  %s\n", (unsigned long long)r[i].start,
                   (unsigned long long)r[i].end, (unsigned long long)r[i].phys,
                   r[i].level == 1 ? "4K" : r[i].level == 2 ? "2M" : "1G",
                   (unsigned long long)((r[i].end - r[i].start) / size), f);
        }
        printf("\n");
    }
    return 0;
}
