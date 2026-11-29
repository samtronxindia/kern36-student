/* crash - fail on purpose, to see how the kernel reports a faulting process.
 *   crash [segv | null | divide | illegal | abort | stack]   (default: segv)
 * The process dies; the shell prints the signal ("Segmentation fault") and $? is 128+N. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

static int deep(int n) {
    volatile char pad[4096];
    pad[0] = (char)n;
    if (n == -1) return 0;   /* never true; keeps the compiler from calling this infinite */
    return deep(n + 1) + pad[0];
}

int main(int argc, char **argv) {
    const char *how = argc > 1 ? argv[1] : "segv";
    printf("crash: about to %s\n", how);
    fflush(stdout);
    if (!strcmp(how, "segv")) *(volatile int *)0xdead0000 = 1;
    else if (!strcmp(how, "null")) { volatile int *p = 0; return *p; }
    else if (!strcmp(how, "divide")) {
        /* A C division by a variable that is always 0 is undefined behaviour and the compiler
         * is free to drop it (it did), so execute the instruction: idiv by 0 raises #DE,
         * which the kernel (and Linux) delivers as SIGFPE. */
        volatile int z = 0;
        int q = 1, r;
        __asm__ volatile("cltd; idivl %2" : "+a"(q), "=&d"(r) : "r"(z) : "cc");
        return q + r;
    }
    else if (!strcmp(how, "illegal")) __asm__ volatile("ud2");
    else if (!strcmp(how, "abort")) abort();
    else if (!strcmp(how, "stack")) return deep(0);
    else { fprintf(stderr, "usage: crash [segv|null|divide|illegal|abort|stack]\n"); return 1; }
    printf("crash: still alive?!\n");
    return 0;
}
