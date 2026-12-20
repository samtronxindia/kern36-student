/* vm-mmap - map, touch, unmap, touch again
 *
 * What it shows: mmap creates a region and maps nothing; each first touch is a
 * demand-zero fault; munmap removes the region, returns its frames to the free pool and
 * invalidates their TLB entries; touching the old address afterwards is a SIGSEGV
 * (not mapped), shown in a child process.
 * OSTEP: chapter 14 (the memory API: mmap/munmap) and chapter 21.
 * Run it under: pagewatch /usr/demo/vm-mmap          pagewatch -v /usr/demo/vm-mmap (TLB invalidations too)
 * Point at: "new mmap region ..., none present yet"; four demand-zero faults; the munmap
 * line (4 present pages unmapped, 4 frames back to the free pool, 4 TLB entries
 * invalidated); the final fault with "no region" -> SIGSEGV.
 *
 *   vm-mmap [PAGES]   default 4 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    long pages = argc > 1 ? atol(argv[1]) : 4;
    if (pages < 1 || pages > 65536) { fprintf(stderr, "usage: vm-mmap [PAGES]\n"); return 2; }
    size_t len = (size_t)pages * 4096;
    char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    printf("vm-mmap: mapped %ld pages at %p\n", pages, (void *)p);
    fflush(stdout);
    for (long i = 0; i < pages; i++) p[i * 4096] = 'x';
    if (munmap(p, len) < 0) { perror("munmap"); return 1; }
    printf("vm-mmap: touched them all, unmapped them; touching %p again in a child\n", (void *)p);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) { p[0] = 'y'; _exit(0); }
    int st = 0;
    waitpid(pid, &st, 0);
    printf("vm-mmap: the child %s\n", WIFSIGNALED(st) ? "was killed by SIGSEGV, as expected" : "survived (?)");
    return WIFSIGNALED(st) ? 0 : 1;
}
