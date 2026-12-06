/* th_segv: one thread writes to address 0 while the main thread waits in pthread_join.
 * The whole process must die with SIGSEGV: the shell shows $? = 139 (128 + 11). Run by the
 * test runner as  sh -c '/ttest/th_segv; echo status=$?'. */
#include "thlib.h"
static void *bad(void *arg) { *(volatile int *)arg = 42; return 0; }
static void *spin(void *arg) { (void)arg; for (;;) sched_yield(); return 0; }
int main(void) {
    pthread_t t, s;
    pthread_create(&s, 0, spin, 0);
    pthread_create(&t, 0, bad, 0);
    pthread_join(t, 0);
    printf("th_segv: still alive (wrong)\n");
    return 0;
}
