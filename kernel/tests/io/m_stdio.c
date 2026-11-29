/* musl stdio / stat / unistd conformance on kern36. */
#include "m_common.h"
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("m_stdio: printf %d %s %5.2f%%\n", 42, "works", 99.5);
    FILE *f = fopen("/iot/m_stdio.txt", "w+");
    CHECK(f != NULL, "musl fopen w+");
    for (int i = 0; i < 1000; i++) fprintf(f, "line %04d %s\n", i, "abcdefghij");
    CHECK(fflush(f) == 0, "musl fflush");
    CHECK(fseek(f, 0, SEEK_END) == 0 && ftell(f) == 1000 * 21, "musl fseek/ftell");
    rewind(f);
    char line[64];
    int n = 0, ok = 1;
    while (fgets(line, sizeof line, f)) {
        char want[64];
        snprintf(want, sizeof want, "line %04d abcdefghij\n", n);
        if (strcmp(line, want)) ok = 0;
        n++;
    }
    CHECK(n == 1000 && ok, "musl fgets reads back 1000 lines");
    CHECK(fclose(f) == 0, "musl fclose");
    struct stat st;
    CHECK(stat("/iot/m_stdio.txt", &st) == 0 && st.st_size == 21000 && S_ISREG(st.st_mode), "musl stat");
    CHECK(lstat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 1 &&
          minor(st.st_rdev) == 3, "musl stat /dev/null major/minor");
    CHECK(access("/iot/m_stdio.txt", R_OK | W_OK) == 0, "musl access");
    CHECK(isatty(0) == 1 && isatty(1) == 1, "musl isatty on the console");
    int p[2];
    CHECK(pipe(p) == 0 && isatty(p[0]) == 0 && errno == ENOTTY, "musl isatty(pipe) is 0 with ENOTTY");
    close(p[0]); close(p[1]);
    char cwd[256];
    CHECK(chdir("/iot") == 0 && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/iot"), "musl chdir/getcwd");
    CHECK(rename("m_stdio.txt", "m_stdio2.txt") == 0 && unlink("m_stdio2.txt") == 0, "musl rename/unlink");
    CHECK(mkdir("mdir", 0700) == 0 && rmdir("mdir") == 0, "musl mkdir/rmdir");
    CHECK(symlink("/iot/f2", "mlink") == 0 && readlink("mlink", cwd, sizeof cwd) == 7, "musl symlink/readlink");
    unlink("mlink");
    struct statvfs sv;
    CHECK(statvfs("/", &sv) == 0 && sv.f_bsize == 4096 && sv.f_blocks > 0, "musl statvfs");
    int fd = open("/iot/m_fd", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC), "musl open O_CLOEXEC");
    CHECK(write(fd, "xyz", 3) == 3 && pread(fd, line, 3, 0) == 3 && !memcmp(line, "xyz", 3), "musl pwrite/pread");
    CHECK(ftruncate(fd, 1) == 0 && lseek(fd, 0, SEEK_END) == 1, "musl ftruncate");
    close(fd);
    unlink("/iot/m_fd");
    FILE *z = fopen("/dev/zero", "r");
    CHECK(z && fread(line, 1, 64, z) == 64 && line[0] == 0, "musl fread /dev/zero");
    if (z) fclose(z);
    errno = 0;
    CHECK(fopen("/no/such/file", "r") == NULL && errno == ENOENT, "musl fopen missing: ENOENT");
    fprintf(stderr, "m_stdio: stderr unbuffered ok\n");
    printf("m_stdio: %d failures\n", fails);
    return fails != 0;
}
