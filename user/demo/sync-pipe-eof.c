/* sync-pipe-eof - when does a reader see end of file?
 *
 *   sync-pipe-eof eof        the reader gets EOF when the last write end is closed
 *   sync-pipe-eof forgot     the reader also holds a write end itself: EOF never comes
 *   sync-pipe-eof epipe      the reader goes away first: the write fails (EPIPE, SIGPIPE)
 *
 * What it shows: OSTEP chapter 5 and 30 (pipes as a bounded buffer with two ends). A
 * reader of an empty pipe sleeps as long as ANY process still has the write end open.
 * "forgot" waits 3 seconds and then reports what is wrong and ends the reader, instead of
 * hanging.
 *
 * Run it under:   lockwatch /usr/demo/sync-pipe-eof eof
 * Point at: "BLOCKS reading pipe N: it is empty", then "closes the last write end of pipe
 * N: readers now see end of file", then the reader continuing with 0 bytes. In "forgot"
 * the reader stays blocked; in "epipe" the write fails with "EPIPE ... SIGPIPE". */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

/* Wait for the child for at most 3 seconds; if it is still there, say why and kill it. */
static void wait_or_kill(pid_t kid, const char *why) {
    for (int i = 0; i < 30; i++) {
        if (waitpid(kid, NULL, WNOHANG) == kid) return;
        usleep(100000);
    }
    printf("%s\n", why);
    kill(kid, SIGKILL);
    waitpid(kid, NULL, 0);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "eof";
    int eof = !strcmp(mode, "eof"), forgot = !strcmp(mode, "forgot"), epipe = !strcmp(mode, "epipe");
    if (!eof && !forgot && !epipe) { fprintf(stderr, "usage: sync-pipe-eof eof|forgot|epipe\n"); return 2; }
    int fd[2];
    if (pipe(fd) < 0) { perror("pipe"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    pid_t kid = fork();
    if (kid < 0) { perror("fork"); return 1; }
    if (kid == 0) {                      /* the reader */
        if (!forgot) close(fd[1]);       /* "forgot": keeps its own copy of the write end */
        if (epipe) { printf("reader: closing my end and leaving\n"); _exit(0); }
        char buf[64];
        for (;;) {
            ssize_t n = read(fd[0], buf, sizeof buf - 1);
            if (n <= 0) { printf("reader: read returned %zd: end of file\n", n); break; }
            buf[n] = 0;
            printf("reader: got \"%s\"\n", buf);
        }
        _exit(0);
    }
    close(fd[0]);
    if (epipe) {
        sleep(1);                        /* let the reader leave */
        signal(SIGPIPE, SIG_IGN);        /* so we see the error instead of dying silently */
        ssize_t n = write(fd[1], "hello", 5);
        printf("writer: write returned %zd (%s)\n", n, n < 0 ? strerror(errno) : "ok");
        waitpid(kid, NULL, 0);
        return 0;
    }
    for (int i = 1; i <= 3; i++) {
        char m[32];
        snprintf(m, sizeof m, "message %d", i);
        printf("writer: sending \"%s\"\n", m);
        if (write(fd[1], m, strlen(m)) < 0) perror("write");
        usleep(300000);
    }
    printf("writer: closing the write end\n");
    close(fd[1]);
    wait_or_kill(kid, "writer: the reader is still waiting 3 s after I closed my end: it holds a write end "
                      "itself, so the pipe can never report end of file. Ended the reader.");
    return 0;
}
