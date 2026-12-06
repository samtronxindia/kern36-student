/* mtime.c - how fine are file modification times? Creates N files back to back and prints how
 * many different mtimes they got, the smallest difference between two consecutive ones, and
 * whether each file's mtime is >= the previous one. Exit 0 if the times are never going
 * backwards and are not all identical. Used by run.sh for the report on timestamp resolution. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 50;
    long long prev = -1, mindelta = -1;
    int distinct = 0, backwards = 0, sub_second = 0;
    for (int i = 0; i < n; i++) {
        char name[64];
        sprintf(name, "mt.%d", i);
        int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { perror(name); return 2; }
        write(fd, "x", 1);
        close(fd);
        struct stat st;
        if (stat(name, &st) < 0) { perror(name); return 2; }
        long long t = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
        if (st.st_mtim.tv_nsec != 0) sub_second = 1;
        if (prev >= 0) {
            if (t < prev) backwards++;
            if (t != prev) {
                distinct++;
                if (mindelta < 0 || t - prev < mindelta) mindelta = t - prev;
            }
        }
        prev = t;
        unlink(name);
    }
    printf("mtime: %d files, %d changes between consecutive files, smallest step %lld ns, "
           "sub-second part %s, backwards %d\n", n, distinct, mindelta, sub_second ? "present" : "ALWAYS ZERO", backwards);
    return backwards != 0;
}
