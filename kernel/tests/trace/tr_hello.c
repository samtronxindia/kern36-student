/* tr_hello: a known sequence of system calls for the strace test (run_trace_tests.py):
 *   write(1, "hello, tracer\n", 14) = 14
 *   open("/no/such/file", O_RDONLY) = -1 ENOENT
 *   getpid() = PID
 *   close(99) = -1 EBADF
 *   syscall_1299(0x1, 0x2, 0x3, 0, 0, 0) = -1 ENOSYS   (a number the kernel does not know)
 *   exit_group(3) */
#include "trlib.h"

int main(void) {
    sc3(SYS_write, 1, "hello, tracer\n", 14);
    sc3(SYS_open, "/no/such/file", 0, 0);
    sc6(SYS_getpid, 0, 0, 0, 0, 0, 0);
    sc1(SYS_close, 99);
    sc3(1299, 1, 2, 3);
    return 3;
}
