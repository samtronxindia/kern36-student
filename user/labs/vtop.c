/* vtop - show how the MMU translates a virtual address, level by level (lab 5).
 *
 *   vtop                    translate a few addresses of vtop itself (code, data, heap, stack)
 *   vtop ADDR...            translate ADDR (hex, 0x optional) in vtop's own address space
 *   vtop -p PID ADDR...     ... in the address space of process PID (root only)
 *
 * The kernel does the walk with its reference code (system call k36_vtop) and reports the
 * physical address of every table, the index used and the 64-bit entry found, so you can
 * check a translation you did by hand. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "../../kernel/include/kernel/uapi_labs.h"

static const char *lname[5] = { "", "PT  ", "PD  ", "PDPT", "PML4" };
int global_counter = 42;            /* lives in the data segment */

static void flags(uint64_t e, int level, char *out) {
    out[0] = 0;
    strcat(out, (e & 1) ? "P" : "-");
    if (!(e & 1)) { strcat(out, " (not present)"); return; }
    strcat(out, (e & 2) ? " W" : " -");
    strcat(out, (e & 4) ? " U" : " -");
    if ((e & 0x80) && (level == 2 || level == 3)) strcat(out, " PS");
    if (e & 0x20) strcat(out, " A");
    if ((e & 0x40) && (level == 1 || (e & 0x80))) strcat(out, " D");
    if (e & (1ULL << 63)) strcat(out, " NX");
}

static int show(int pid, uint64_t va, const char *what) {
    struct k36_vtop t;
    long r = syscall(K36_SYS_VTOP, pid, va, &t);
    if (r < 0) { fprintf(stderr, "vtop: k36_vtop failed (%ld)\n", r); return 1; }
    printf("virtual address 0x%016llx%s%s\n", (unsigned long long)va, what ? "  " : "", what ? what : "");
    if (t.status == K36_VTOP_NONCANONICAL) {
        printf("  not canonical: bits 63..47 are not all equal (using it is a #GP fault)\n\n");
        return 0;
    }
    printf("  split: PML4 index %llu, PDPT index %llu, PD index %llu, PT index %llu, offset 0x%03llx\n",
           (unsigned long long)((va >> 39) & 511), (unsigned long long)((va >> 30) & 511),
           (unsigned long long)((va >> 21) & 511), (unsigned long long)((va >> 12) & 511),
           (unsigned long long)(va & 0xfff));
    for (int i = 0; i < t.nlevels; i++) {
        char f[64];
        const struct k36_vtop_level *l = &t.lv[i];
        flags(l->entry, (int)l->level, f);
        printf("  level %u %s table at phys 0x%-9llx entry [%3u] = 0x%016llx  %s\n", l->level,
               lname[l->level], (unsigned long long)l->table, l->index, (unsigned long long)l->entry, f);
    }
    if (t.status == K36_VTOP_NOT_PRESENT) {
        printf("  => not mapped: the level-%d entry is not present (a page fault if touched)\n\n", t.level);
        return 0;
    }
    uint64_t size = t.page_size, frame = t.phys & ~(size - 1);
    printf("  => %s page at frame 0x%llx + offset 0x%llx = physical 0x%llx\n",
           size == 4096 ? "4 KiB" : size == (2ULL << 20) ? "2 MiB" : "1 GiB",
           (unsigned long long)frame, (unsigned long long)(t.phys - frame), (unsigned long long)t.phys);
    printf("     effective permissions: %s, %s, %s\n\n", t.writable ? "writable" : "read-only",
           t.user ? "user" : "kernel only", t.executable ? "executable" : "no-execute");
    return 0;
}

int main(int argc, char **argv) {
    int pid = 0, i = 1, rc = 0;
    if (argc > 2 && !strcmp(argv[1], "-p")) { pid = atoi(argv[2]); i = 3; }
    if (i < argc && argv[i][0] == '-') {
        fprintf(stderr, "usage: vtop [-p PID] [ADDR...]\n");
        return 2;
    }
    if (i >= argc) {
        int on_stack = 7;
        char *heap = malloc(100);
        heap[0] = 1;                                   /* touch it so the page exists */
        printf("vtop: process %d translating some of its own addresses\n\n", getpid());
        rc |= show(0, (uint64_t)(uintptr_t)&main, "(main: program code)");
        rc |= show(0, (uint64_t)(uintptr_t)&global_counter, "(global_counter: data)");
        rc |= show(0, (uint64_t)(uintptr_t)heap, "(malloc'ed memory: heap)");
        rc |= show(0, (uint64_t)(uintptr_t)&on_stack, "(a local variable: stack)");
        rc |= show(0, 0x10000, "(never mapped: NULL guard)");
        rc |= show(0, 0xffff800000123456ULL, "(kernel direct map of physical 0x123456)");
        free(heap);
        return rc;
    }
    for (; i < argc; i++) rc |= show(pid, strtoull(argv[i], NULL, 16), NULL);
    return rc;
}
