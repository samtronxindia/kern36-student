/* tr_fork: fork; the child writes "child\n" and exits with 7; the parent waits for it,
 * writes "parent\n" and exits with 0. For strace -f (run_trace_tests.py). */
#include "trlib.h"

int main(void) {
    long pid = sc6(SYS_fork, 0, 0, 0, 0, 0, 0);
    if (pid == 0) {
        sc3(SYS_write, 1, "child\n", 6);
        return 7;
    }
    int status = 0;
    sc4(SYS_wait4, pid, &status, 0, 0);
    sc3(SYS_write, 1, "parent\n", 7);
    return 0;
}
