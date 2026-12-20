/* sync-prodcons - a fast producer, a slow consumer, one pipe
 *
 *   sync-prodcons [-n ITEMS] [-d MS]     default: 12 items of 4096 bytes, 150 ms
 *
 * What it shows: OSTEP chapter 30 (condition variables, the bounded buffer). A kern36
 * pipe holds 16 KiB. The producer (the parent) writes 4 KiB items as fast as it can; the
 * consumer (the child) takes one item and then sleeps for MS milliseconds. After four
 * items the pipe is FULL and the producer's write() cannot complete: the process sleeps
 * until the consumer has made room. That sleep is the condition variable of the bounded
 * buffer: "not_full".
 *
 * Run it under:   lockwatch /usr/demo/sync-prodcons      (writer blocks, reader wakes it)
 * Point at: "BLOCKS writing ... it is full", the consumer's broadcast on "pipe N not_full"
 * that follows, then "continues writing after waiting ...". Each item carries its number,
 * so the program's own output also shows the order. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#define ITEM 4096

int main(int argc, char **argv) {
    int items = 12, ms = 150, c;
    while ((c = getopt(argc, argv, "n:d:")) != -1) {
        if (c == 'n') items = atoi(optarg);
        else if (c == 'd') ms = atoi(optarg);
        else { fprintf(stderr, "usage: sync-prodcons [-n ITEMS] [-d MS]\n"); return 2; }
    }
    int fd[2];
    if (pipe(fd) < 0) { perror("pipe"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    pid_t kid = fork();
    if (kid < 0) { perror("fork"); return 1; }
    if (kid == 0) {                      /* the consumer */
        close(fd[1]);
        static char buf[ITEM];
        for (int got = 0; ; ) {
            ssize_t n = 0, r;
            while (n < ITEM && (r = read(fd[0], buf + n, ITEM - n)) > 0) n += r;
            if (n < ITEM) break;
            printf("            consumer: took item %d\n", ++got);
            usleep(ms * 1000);           /* slow: the buffer fills up meanwhile */
        }
        _exit(0);
    }
    close(fd[0]);
    static char item[ITEM];
    for (int i = 1; i <= items; i++) {
        memset(item, 'A' + i % 26, sizeof item);
        printf("producer: writing item %d\n", i);
        if (write(fd[1], item, ITEM) != ITEM) { perror("write"); return 1; }
    }
    close(fd[1]);                        /* no more items: the consumer will see end of file */
    int st;
    waitpid(kid, &st, 0);
    printf("producer: done, all %d items consumed\n", items);
    return 0;
}
