/* io-sequential - read a file front to back: sequential disk reads
 *
 *   io-sequential [-n BLOCKS] [FILE]       default: 32 blocks of 4 KiB in /tmp/io-demo.dat
 *
 * What it shows: OSTEP chapter 37 (hard disk drives): a sequential read asks for the next
 * block each time, so every request starts where the previous one ended: no seek, no
 * rotational delay, the fastest way to use a disk. The file is created first if it does
 * not exist (and flushed to the disk); the read pass that follows is what to watch.
 * (K36FS keeps file DATA out of its cache, so every read() is a disk request.)
 *
 * Run it under:   iowatch /usr/demo/io-sequential        then   iowatch /usr/demo/io-random   to compare
 * Point at: "(sequential)" at the end of each line and the summary "sequential: N of N". */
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
        else { fprintf(stderr, "usage: io-sequential [-n BLOCKS] [FILE]\n"); return 2; }
    }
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
    printf("reading %s from the first block to the last\n", path);
    fflush(stdout);
    int blocks = 0;
    while (read(fd, buf, BS) == BS) blocks++;
    printf("read %d blocks in order\n", blocks);
    close(fd);
    return 0;
}
