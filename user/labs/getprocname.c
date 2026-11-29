/* getprocname - lab 3: try the k36_getprocname system call.
 *   getprocname            the name of this process (pid 0 = "myself")
 *   getprocname PID...     the names of those processes
 * Compare with `ps`. Errors are printed with perror (e.g. "No such process"). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <k36_labs.h>

static int show(int pid) {
    char name[32];
    long n = k36_getprocname(pid, name, sizeof name);
    if (n < 0) {
        char what[48];
        snprintf(what, sizeof what, "getprocname: pid %d", pid);
        perror(what);
        return 1;
    }
    printf("%d: %s (%ld characters)\n", pid, name, n);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2)
        return show(0);
    int status = 0;
    for (int i = 1; i < argc; i++)
        status |= show(atoi(argv[i]));
    return status;
}
