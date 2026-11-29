/* fdcheck - lab 2 test helper: prints which descriptors 0..19 are open, e.g. "open: 0 1 2",
 * on standard error (standard output may be the pipe), then copies stdin to stdout. */
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    char msg[128];
    int len = snprintf(msg, sizeof msg, "open:");
    for (int fd = 0; fd < 20; fd++)
        if (fcntl(fd, F_GETFD) != -1)
            len += snprintf(msg + len, sizeof msg - (size_t)len, " %d", fd);
    msg[len++] = '\n';
    write(2, msg, (size_t)len);
    if (isatty(0) == 0) {
        char buf[512];
        ssize_t n;
        while ((n = read(0, buf, sizeof buf)) > 0)
            write(1, buf, (size_t)n);
    }
    return 0;
}
