/* lab5test - run the lab 5 (paging) tests inside kern36.
 *
 *   lab5test                 all core tests
 *   lab5test TEST...         only these: index canonical walk-user walk-kernel walk-synthetic
 *                            map fault (stretch, unit test) walk-pat map-hidden (hidden)
 *
 * The tests run in the kernel (system call k36_labtest); the detailed report of the first
 * mismatch is printed by the kernel on the console (lines starting with "lab5:"). Before
 * the walk tests this program builds an interesting address space for itself: sparse
 * memory, a region far away (another PML4 entry), read-only and PROT_NONE pages, shared
 * memory, and copy-on-write pages after a fork. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "../../kernel/include/kernel/uapi_labs.h"

static const struct { const char *name; int num; int core; } tests[] = {
    { "index", LAB5_T_INDEX, 1 },          { "canonical", LAB5_T_CANONICAL, 1 },
    { "walk-user", LAB5_T_WALK_USER, 1 },  { "walk-kernel", LAB5_T_WALK_KERN, 1 },
    { "walk-synthetic", LAB5_T_WALK_SYNTH, 1 }, { "map", LAB5_T_MAP, 1 },
    { "fault", LAB5_T_FAULT_UNIT, 0 },     { "walk-pat", LAB5_T_WALK_HIDDEN, 0 },
    { "map-hidden", LAB5_T_MAP_HIDDEN, 0 },
};
#define NTESTS (int)(sizeof tests / sizeof tests[0])

static void build_address_space(void) {
    /* sparse anonymous memory: touch every third page of 8 MiB */
    char *big = mmap(NULL, 8 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (big != MAP_FAILED) for (long off = 0; off < (8 << 20); off += 3 * 4096) big[off] = 1;
    /* far away: PML4 entry 2 */
    char *far = mmap((void *)0x0000010000000000ULL, 64 << 10, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (far != MAP_FAILED) { far[0] = 1; far[40000] = 2; }
    /* read-only memory (read once so a page exists) */
    volatile char *ro = mmap(NULL, 16 << 10, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ro != MAP_FAILED) { char c = ro[0]; c += ro[8192]; (void)c; }
    /* a PROT_NONE page in the middle of touched memory */
    char *guard = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guard != MAP_FAILED) { memset(guard, 7, 3 * 4096); mprotect(guard + 4096, 4096, PROT_NONE); }
    /* shared memory (populated at mmap time) */
    char *sh = mmap(NULL, 32 << 10, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh != MAP_FAILED) sh[0] = 3;
    /* heap */
    char *h = malloc(300000);
    if (h) memset(h, 5, 300000);
    /* fork: our writable pages become read-only copy-on-write pages */
    pid_t c = fork();
    if (c == 0) _exit(0);
    if (c > 0) waitpid(c, NULL, 0);
}

static int run(int i) {
    long r = syscall(K36_SYS_LABTEST, 5, tests[i].num, 0L);
    if (r == -38) { printf("LAB5TEST %s ERROR (kernel without the lab system calls)\n", tests[i].name); return 1; }
    printf("LAB5TEST %s %s\n", tests[i].name, r == 0 ? "PASS" : "FAIL");
    fflush(stdout);
    return r != 0;
}

int main(int argc, char **argv) {
    build_address_space();
    int fails = 0;
    if (argc == 1) {
        for (int i = 0; i < NTESTS; i++) if (tests[i].core) fails += run(i);
    } else {
        for (int a = 1; a < argc; a++) {
            int found = 0;
            for (int i = 0; i < NTESTS; i++)
                if (!strcmp(argv[a], tests[i].name)) { fails += run(i); found = 1; }
            if (!found) { fprintf(stderr, "lab5test: unknown test '%s'\n", argv[a]); return 2; }
        }
    }
    printf("LAB5TEST done: %d failed\n", fails);
    return fails ? 1 : 0;
}
