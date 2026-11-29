/* lab6pipe - real pipes through YOUR bounded buffer (lab 6 stretch).
 * Boot with CMDLINE="pipebuf=lab", then run lab6pipe (or, without that boot option:
 * lab6test --pipebuf lab6pipe). Checks, with ordinary processes and
 * pipe(2): 4 MiB through a pipe unchanged; end of file; SIGPIPE/EPIPE; O_NONBLOCK; EINTR;
 * 4 writers whose 512-byte writes are never interleaved. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "../../kernel/include/kernel/uapi_labs.h"

static int fails;
static void check(int ok, const char *what) {
    printf("LAB6PIPE %s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}
static void on_sig(int s) { (void)s; }

int main(void) {
    check(syscall(K36_SYS_LABTEST, 6, LAB6_T_PIPEBUF_MINE, 0) == 1,
          "your buffer is behind this program's pipes (pipebuf=lab, or lab6test --pipebuf lab6pipe)");
    int fd[2];

    /* 1. bulk data, odd sizes */
    pipe(fd);
    pid_t c = fork();
    if (c == 0) {
        close(fd[0]);
        static char buf[7001];
        unsigned x = 1;
        for (long sent = 0; sent < (4L << 20);) {
            long n = sizeof buf;
            if (n > (4L << 20) - sent) n = (4L << 20) - sent;
            for (long i = 0; i < n; i++) { x = x * 1103515245 + 12345; buf[i] = (char)(x >> 16); }
            if (write(fd[1], buf, (size_t)n) != n) _exit(1);
            sent += n;
        }
        _exit(0);
    }
    close(fd[1]);
    unsigned x = 1;
    long got = 0, bad = 0;
    char rb[3001];
    for (;;) {
        long n = read(fd[0], rb, sizeof rb);
        if (n <= 0) break;
        for (long i = 0; i < n; i++) { x = x * 1103515245 + 12345; if (rb[i] != (char)(x >> 16)) bad++; }
        got += n;
    }
    int s;
    waitpid(c, &s, 0);
    close(fd[0]);
    check(got == (4L << 20) && bad == 0 && WIFEXITED(s) && WEXITSTATUS(s) == 0,
          "4 MiB through a pipe in odd-sized pieces arrive complete and unchanged, then end of file");

    /* 2. EPIPE / SIGPIPE */
    pipe(fd);
    close(fd[0]);
    signal(SIGPIPE, SIG_IGN);
    long r = write(fd[1], "x", 1);
    check(r == -1 && errno == EPIPE, "write with no reader: -1, errno EPIPE");
    signal(SIGPIPE, SIG_DFL);
    close(fd[1]);
    pipe(fd);
    c = fork();
    if (c == 0) { close(fd[0]); for (;;) write(fd[1], "yyyyyyyy", 8); }
    close(fd[1]);
    read(fd[0], rb, 100);
    close(fd[0]);
    waitpid(c, &s, 0);
    check(WIFSIGNALED(s) && WTERMSIG(s) == SIGPIPE, "a writer blocked on a full pipe dies of SIGPIPE when the reader closes");

    /* 3. non-blocking */
    pipe(fd);
    fcntl(fd[0], F_SETFL, O_NONBLOCK);
    fcntl(fd[1], F_SETFL, O_NONBLOCK);
    r = read(fd[0], rb, 10);
    check(r == -1 && errno == EAGAIN, "O_NONBLOCK read of an empty pipe: EAGAIN");
    long total = 0;
    for (;;) { long n = write(fd[1], rb, sizeof rb); if (n < 0) break; total += n; }
    check(errno == EAGAIN && total >= 4096, "O_NONBLOCK writes fill the pipe, then EAGAIN");
    close(fd[0]); close(fd[1]);

    /* 4. EINTR: a reader blocked in read() gets a signal */
    pipe(fd);
    c = fork();
    if (c == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_sig;
        sigaction(SIGUSR1, &sa, NULL);
        long n = read(fd[0], rb, 10);
        _exit(n == -1 && errno == EINTR ? 0 : 1);
    }
    usleep(100000);
    kill(c, SIGUSR1);
    int ok = 0;
    for (int i = 0; i < 200; i++) { if (waitpid(c, &s, WNOHANG) == c) { ok = WIFEXITED(s) && WEXITSTATUS(s) == 0; break; } usleep(10000); }
    if (!ok) kill(c, SIGKILL);
    check(ok, "a blocked read interrupted by a signal returns -1, errno EINTR");
    close(fd[0]); close(fd[1]);

    /* 5. atomic writes from 4 processes */
    pipe(fd);
    for (int w = 0; w < 4; w++) {
        if (fork() == 0) {
            char blk[512];
            close(fd[0]);
            for (int i = 0; i < 200; i++) { memset(blk, 'a' + w * 4 + i % 4, sizeof blk); write(fd[1], blk, sizeof blk); }
            _exit(0);
        }
    }
    close(fd[1]);
    static char all[4 * 200 * 512];
    long n = 0;
    for (;;) { long k = read(fd[0], all + n, sizeof all - (size_t)n < 1000 ? sizeof all - (size_t)n : 1000); if (k <= 0) break; n += k; }
    while (wait(NULL) > 0) ;
    long mixed = 0;
    for (long i = 0; i + 512 <= n; i += 512) for (int k = 1; k < 512; k++) if (all[i + k] != all[i]) { mixed++; break; }
    check(n == (long)sizeof all && mixed == 0, "4 writers x 200 writes of 512 bytes: no write is split or mixed");
    close(fd[0]);

    printf("LAB6PIPE summary: %d failed\n", fails);
    return fails ? 1 : 0;
}
