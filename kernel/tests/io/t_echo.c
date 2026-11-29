/* t_echo ARGS...: print the arguments (pipeline test).
 * t_echo -fds FD...: print "open" or "closed" for each descriptor (FD_CLOEXEC test). */
#include "sys.h"

int main(int argc, char **argv) {
    char buf[512];
    int k = 0;
    int fds = argc > 1 && !scmp(argv[1], "-fds");
    for (int i = fds ? 2 : 1; i < argc; i++) {
        if (k) buf[k++] = ' ';
        if (fds) {
            int fd = 0;
            for (const char *p = argv[i]; *p; p++) fd = fd * 10 + (*p - '0');
            const char *s = sc2(SYS_fcntl, fd, K_F_GETFD) >= 0 ? "open" : "closed";
            k += fmt(buf + k, sizeof buf - (size_t)k, "%s", s);
        } else {
            k += fmt(buf + k, sizeof buf - (size_t)k, "%s", argv[i]);
        }
    }
    buf[k++] = '\n';
    return sys_write(1, buf, (size_t)k) == k ? 0 : 1;
}
