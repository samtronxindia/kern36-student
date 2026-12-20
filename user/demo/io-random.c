/* io-random - read a file's blocks in random order: disk jumps
 *
 *   io-random [-n BLOCKS] [FILE]       default: 32 blocks of 4 KiB in /tmp/io-demo.dat
 *
 * What it shows: OSTEP chapter 37 (hard disk drives). The same blocks as io-sequential,
 * but each request goes somewhere else: the disk arm would have to move (seek) and wait for
 * the platter to turn (rotation) before every one. On a real hard disk the random version
 * is 10 to 100 times slower for the same amount of data; QEMU's virtual disk has no arm,
 * so look at the PATTERN of sector numbers ("jump of ... sectors"), not at the times.
 * The order is a fixed shuffle (same every run), so lectures are repeatable.
 *
 * Run it under:   iowatch /usr/demo/io-random        (compare with iowatch /usr/demo/io-sequential)
 * Point at: "jump of N sectors" on almost every line; the summary's low "sequential" share. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BS 4096

int main(int argc, char **argv) {
    int n = 32, c;
    while ((c = getopt(argc, argv, "n:")) != -1) {
        if (c == 'n') n = atoi(optarg);
        else { fprintf(stderr, "usage: io-random [-n BLOCKS] [FILE]\n"); return 2; }
    }
    if (n < 2) n = 2;
    const char *path = optind < argc ? argv[optind] : "/tmp/io-demo.dat";
    static char buf[BS];
    if (access(path, R_OK) < 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { perror(path); return 1; }
        for (int i = 0; i < n; i++) {
            memset(buf, 'a' + i % 26, BS);
            if (write(fd, buf, BS) != BS) { perror("write"); return 1; }
        }
        fsync(fd);
        close(fd);
        printf("created %s (%d blocks of %d bytes)\n", path, n, BS);
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); return 1; }
    int *order = malloc(sizeof(int) * (size_t)n);
    for (int i = 0; i < n; i++) order[i] = i;
    unsigned x = 2463534242u;                 /* xorshift: a fixed shuffle */
    for (int i = n - 1; i > 0; i--) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        int j = (int)(x % (unsigned)(i + 1)), t = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    printf("reading the %d blocks of %s in random order\n", n, path);
    fflush(stdout);
    int done = 0;
    for (int i = 0; i < n; i++) {
        if (lseek(fd, (off_t)order[i] * BS, SEEK_SET) < 0 || read(fd, buf, BS) != BS) break;
        done++;
    }
    printf("read %d blocks\n", done);
    close(fd);
    return 0;
}
