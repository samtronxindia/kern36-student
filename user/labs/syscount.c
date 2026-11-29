/* syscount - lab 3 stretch: how many system calls does a program make?
 *   syscount            prints this program's own count at a few points
 * Uses k36_syscount() (user/include/k36_labs.h), which you implement in
 * kernel/syscall/sys_lab3.c. Every system call counts, including k36_syscount itself. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <k36_labs.h>

int main(void) {
    long start = k36_syscount();
    if (start < 0) {
        fprintf(stderr, "syscount: k36_syscount: %s (is the stretch part done?)\n", strerror(errno));
        return 1;
    }
    long a = k36_syscount();
    for (int i = 0; i < 100; i++)
        getppid();
    long b = k36_syscount();
    printf("system calls so far: %ld at the start of main (made by the C library start-up and\n"
           "this call), %ld one call later, %ld after 100 x getppid()\n", start, a, b);
    return 0;
}
