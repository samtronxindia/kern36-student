/* vm-cow - copy-on-write: a page is copied only on a write
 *
 * What it shows: fork copies the page TABLES, not the pages. Every private page becomes
 * read-only in both processes and is shared. The child then writes to some pages of an
 * array (default 3 of 8): exactly those pages fault and are copied into new frames; the
 * pages nobody writes stay shared. After the child has exited, the parent writes one
 * page: nobody shares it any more, so the kernel just makes it writable again (no copy).
 * OSTEP: chapter 23 (copy-on-write, the VAX/VMS and Linux discussion) and chapter 5 (fork).
 * Run it under: pagewatch /usr/demo/vm-cow           pagewatch -v /usr/demo/vm-cow 8 5
 * Point at: the fork line (how many pages became shared, how many page-table pages the
 * child got), then one "copy-on-write: frame X (shared by 2) copied to new frame Y" per
 * page the child writes (plus one for the child's stack), and at the end the parent's
 * "copy-on-write, nobody else uses frame ... made writable, no copy".
 *
 *   vm-cow [PAGES [WRITES]]   default 8 pages, the child writes to 3 of them */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    long pages = argc > 1 ? atol(argv[1]) : 8, writes = argc > 2 ? atol(argv[2]) : 3;
    if (pages < 1 || pages > 4096 || writes < 0 || writes > pages) {
        fprintf(stderr, "usage: vm-cow [PAGES [WRITES]]\n");
        return 2;
    }
    char *a = mmap(NULL, (size_t)pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) { perror("mmap"); return 1; }
    for (long i = 0; i < pages; i++) a[i * 4096] = 'p';   /* all present before the fork */
    printf("vm-cow: array of %ld pages at %p-%p, all touched; forking\n", pages, (void *)a,
           (void *)(a + pages * 4096));
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        /* pages 0, 2, 4, ... then 1, 3, 5, ...: each page at most once */
        long half = (pages + 1) / 2;
        for (long i = 0; i < writes; i++) a[(i < half ? 2 * i : 2 * (i - half) + 1) * 4096] = 'c';
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    printf("vm-cow: the child wrote to %ld page%s and exited; the parent still sees '%c'\n", writes,
           writes == 1 ? "" : "s", a[0]);
    fflush(stdout);
    a[0] = 'P';                         /* the last owner: no copy needed */
    return 0;
}
