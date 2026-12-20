/* vm-sparse - a huge mapping that costs almost nothing
 *
 * What it shows: a process maps a large region (default: half of the free memory, at most
 * 1 GiB) and touches one page every 16 MiB. Its VIRTUAL size is the whole region, but only
 * the touched pages are resident (have frames), plus the few page-table pages needed to
 * reach them: one page table maps 2 MiB, so pages 16 MiB apart each need their own.
 * OSTEP: chapter 20 (multi-level page tables: why a sparse address space needs few
 * tables) and chapter 21 (demand paging).
 * Run it under: plain (the numbers)   or   pagewatch /usr/demo/vm-sparse   or   pagewatch -m /usr/demo/vm-sparse
 * Point at: the virtual size vs the resident size; every fault also allocating a new page
 * table ("+1 page-table page"), because the touched pages are more than 2 MiB apart.
 *
 *   vm-sparse [MIB [STRIDE_MIB]] */
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#include <k36.h>

static void sizes(const char *when) {
    struct k36_procinfo pi;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++)
        if (pi.pid == getpid()) {
            printf("vm-sparse: %s: virtual size %llu KiB, resident %llu KiB\n", when,
                   (unsigned long long)pi.vm_bytes / 1024, (unsigned long long)pi.rss_bytes / 1024);
            return;
        }
    printf("vm-sparse: %s: (k36_procinfo is not available: not kern36)\n", when);
}

int main(int argc, char **argv) {
    long mib = argc > 1 ? atol(argv[1]) : 0, stride = argc > 2 ? atol(argv[2]) : 16;
    if (mib <= 0) {
        struct sysinfo si;
        mib = sysinfo(&si) == 0 ? (long)((unsigned long long)si.freeram * si.mem_unit / 2 >> 20) : 256;
        if (mib > 1024) mib = 1024;
        mib &= ~15L;
        if (mib < 16) mib = 16;
    }
    if (stride < 1) { fprintf(stderr, "usage: vm-sparse [MIB [STRIDE_MIB]]\n"); return 2; }
    sizes("before");
    char *p = mmap(NULL, (size_t)mib << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    printf("vm-sparse: mapped %ld MiB at %p\n", mib, (void *)p);
    sizes("after mmap");
    long touched = 0;
    for (long off = 0; off < mib; off += stride, touched++) p[off << 20] = 1;
    printf("vm-sparse: touched %ld pages, one every %ld MiB\n", touched, stride);
    sizes("after touching");
    return 0;
}
