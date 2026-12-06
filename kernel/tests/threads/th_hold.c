/* th_hold N: a process with N extra threads that all sleep, for ps -L / top -H checks: it
 * prints "ready PID" and waits to be killed. */
#include "thlib.h"
static void *sleeper(void *arg) { (void)arg; for (;;) pause(); return 0; }
int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 3;
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, 0, sleeper, 0); }
    printf("ready %d\n", getpid());
    fflush(stdout);
    for (;;) pause();
}
