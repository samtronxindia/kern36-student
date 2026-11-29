/* kernel-repro (fixed): utimensat(2) must change the times. Prints "mtime 0 ok" on Linux and on
 * kern36 (it used to print the current time and FAIL: sys_utimensat only validated its
 * arguments). Affects touch -d, cp -p, tar-like tools, make. */
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

int main(void) {
    const char *p = "/tmp/utimensat_repro";
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror(p); return 2; }
    close(fd);
    struct timespec t[2] = { { 0, 0 }, { 0, 0 } };
    int r = utimensat(AT_FDCWD, p, t, 0);
    struct stat st;
    stat(p, &st);
    unlink(p);
    printf("utimensat returned %d, mtime %ld %s\n", r, (long)st.st_mtime, st.st_mtime == 0 ? "ok" : "FAIL");
    return st.st_mtime != 0;
}
