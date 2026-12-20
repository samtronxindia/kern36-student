/* vm-segfault - three ways to get "Segmentation fault", explained
 *
 * What it shows: a page fault is not always resolved. The kernel looks up the faulting
 * address in the process's regions: no region at all (a NULL pointer; an address just
 * past the end of the heap) -> SIGSEGV "not mapped"; a region that does not allow the
 * access (writing to the program's own code, which is read-only) -> SIGSEGV
 * "protection". Each case runs in a child process so the demo itself survives.
 * OSTEP: chapter 13 and 15 (protection, "segmentation fault") and chapter 21.
 * Run it under: pagewatch /usr/demo/vm-segfault          (or one case: pagewatch /usr/demo/vm-segfault null)
 * Point at: "(no region: the first 64 KiB are never mapped, a NULL pointer)"; the code
 * region shown as r-x and "the region is not writable"; the free gap reported around the
 * address beyond the heap; and the child killed by SIGSEGV each time.
 *
 *   vm-segfault [null | code | heap | all]   default all */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static void null_ptr(void) { volatile int *p = 0; (void)*p; }
static void write_code(void) { volatile char *p = (volatile char *)(uintptr_t)&write_code; *p = 0; }
static void past_heap(void) {
    uintptr_t end = ((uintptr_t)sbrk(0) + 4095) & ~(uintptr_t)4095;   /* end of the heap region */
    volatile char *p = (volatile char *)(end + 16 * 4096);              /* 64 KiB beyond it */
    *p = 1;
}

static int run(const char *name, const char *what, void (*fn)(void)) {
    printf("vm-segfault: %s: %s\n", name, what);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) { fn(); _exit(0); }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) printf("vm-segfault: %s: child %d killed by signal %d (%s)\n", name, pid,
                                WTERMSIG(st), WTERMSIG(st) == SIGSEGV ? "SIGSEGV" : "?");
    else printf("vm-segfault: %s: child %d exited with %d (no fault?)\n", name, pid, WEXITSTATUS(st));
    fflush(stdout);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *c = argc > 1 ? argv[1] : "all";
    int all = !strcmp(c, "all"), bad = 0, any = 0;
    if (all || !strcmp(c, "null")) { any = 1; bad += run("null", "read through a NULL pointer", null_ptr); }
    if (all || !strcmp(c, "code")) { any = 1; bad += run("code", "write into the program's own code", write_code); }
    if (all || !strcmp(c, "heap")) { any = 1; bad += run("heap", "write 64 KiB past the end of the heap", past_heap); }
    if (!any) { fprintf(stderr, "usage: vm-segfault [null | code | heap | all]\n"); return 2; }
    return bad ? 1 : 0;
}
