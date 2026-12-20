/* io-fsync - write a file, fsync it: watch the journal commit
 *
 *   io-fsync [-n FILES] [FILE]       default: one file /tmp/io-fsync.txt; -n FILES creates
 *                                    FILES files, each followed by an fsync
 *
 * What it shows: OSTEP chapter 42 (crash consistency: journaling) and 39 (files).
 * write() only puts the data in memory; the filesystem collects the change in a
 * TRANSACTION. fsync() makes it durable: the changed blocks are written to the JOURNAL
 * first, the disk is told to flush, then a COMMIT RECORD is written, flushed again, and
 * fsync returns. Only later (the checkpoint) are the blocks copied to their home places;
 * a crash before that is repaired at the next mount by replaying the journal.
 * With -n 80 or more the journal fills up and you see a checkpoint too.
 *
 * Run it under:   iowatch -j /usr/demo/io-fsync
 * Point at: transaction begins, blocks join it, then (at fsync) step 1 "written to the
 * JOURNAL", step 2 flush, step 3 commit record, "COMMITTED", each disk write tagged
 * [journal]; no [home] write until the checkpoint. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int files = 1, c;
    while ((c = getopt(argc, argv, "n:")) != -1) {
        if (c == 'n') files = atoi(optarg);
        else { fprintf(stderr, "usage: io-fsync [-n FILES] [FILE]\n"); return 2; }
    }
    const char *base = optind < argc ? argv[optind] : "/tmp/io-fsync.txt";
    for (int i = 0; i < files; i++) {
        char path[256];
        if (files == 1) snprintf(path, sizeof path, "%s", base);
        else snprintf(path, sizeof path, "%s.%d", base, i);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { perror(path); return 1; }
        char text[100];
        int n = snprintf(text, sizeof text, "file %d: written, then made durable with fsync\n", i);
        if (write(fd, text, (size_t)n) != n) { perror("write"); return 1; }
        if (files == 1) { printf("wrote %d bytes to %s: they are in memory, not yet safe\n", n, path); fflush(stdout); }
        if (fsync(fd) < 0) { perror("fsync"); return 1; }
        if (files == 1) printf("fsync returned: %s is durable (journal committed)\n", path);
        close(fd);
    }
    if (files > 1) printf("%d files written and fsynced\n", files);
    return 0;
}
