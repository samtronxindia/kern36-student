/* k36run - run one grading command inside kern36 and report the result on the console.
 * Part of the lab autograder (labs/tools/grade.py); built with user/tools/k36-cc.
 *
 *   k36run -k NONCE -n ID [-t SECONDS] [-i INPUT_FILE] [-m MAX_BYTES] [-w] COMMAND
 *
 * COMMAND is run by /bin/sh -c in a child process that is the leader of a new process
 * group, with stdin from INPUT_FILE (default /dev/null) and stdout/stderr captured through
 * pipes (read continuously; at most MAX_BYTES of each are kept, the rest is counted, so an
 * endless writer cannot fill the disk or the console).
 * If it has not finished after SECONDS (default 10) the whole process group is killed with
 * SIGKILL, so a deadlocked student program can never hang the grader. Afterwards whatever
 * is left of the group is killed too. Then the result is printed as lines the grader parses
 * (the output is hex-encoded so that nothing a program prints can confuse the parser):
 *
 *   @@K36G NONCE R ID status=<wait status> exit=<code|-1> sig=<signal|0> timeout=<0|1> ms=<elapsed>
 *   @@K36G NONCE O ID <hex>     stdout, 48 bytes per line (at most MAX_BYTES, default 64 KiB)
 *   @@K36G NONCE E ID <hex>     stderr
 *   @@K36G NONCE C ID <hex>     (-w only) one line of text per watched process image, see below
 *   @@K36G NONCE Z ID <stdout size> <stderr size>
 *
 * -w: the command is WATCHED (system call k36_watch, kernel/proc/watch.c): the kernel records,
 * for the command and every process it starts, how many pipe/fork/dup calls each process image
 * made and which program it exec'd. The C lines are, hex-encoded:
 *   watch n=<records> dropped=<lost records>        (or: watch error=<-errno>)
 *   pid=P parent=Q end=exec|exit name=PROG next=PROG2 pipe=A fork=B dup=C   (one per image)
 * The grader uses them to check that a lab program did the work itself (labs/lab2).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../../kernel/include/kernel/uapi_labs.h"

static const char *nonce = "x", *id = "0";

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) ;
}

/* write(2) the whole buffer (the console is slow, writes may be partial) */
static void put(const char *s, size_t n) {
    while (n > 0) {
        ssize_t w = write(1, s, n);
        if (w < 0) { if (errno == EINTR) continue; return; }
        s += w; n -= (size_t)w;
    }
}

/* Captured output: at most `max` bytes are kept, the rest is read and counted. */
struct capture {
    int fd;                 /* read end of the pipe, -1 once it reached end-of-file */
    char *buf;
    long kept, total;
};

static void drain(struct capture *c, long max) {
    char tmp[4096];
    for (;;) {
        ssize_t n = read(c->fd, tmp, sizeof tmp);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {           /* EOF (or error): every writer is gone */
            if (n == 0 || errno != EAGAIN) { close(c->fd); c->fd = -1; }
            return;
        }
        long take = n;
        if (c->kept + take > max) take = max - c->kept;
        if (take > 0) { memcpy(c->buf + c->kept, tmp, (size_t)take); c->kept += take; }
        c->total += n;
        if (n < (ssize_t)sizeof tmp) return;
    }
}

/* one "@@K36G NONCE TAG ID <hex>" line for n <= 160 bytes */
static void hexline(char tag, const char *data, long n) {
    static const char hex[] = "0123456789abcdef";
    char line[400];
    if (n > 160) n = 160;
    int len = snprintf(line, sizeof line, "@@K36G %s %c %s ", nonce, tag, id);
    for (long i = 0; i < n; i++) {
        unsigned char b = (unsigned char)data[i];
        line[len++] = hex[b >> 4];
        line[len++] = hex[b & 15];
    }
    line[len++] = '\n';
    put(line, (size_t)len);
}

static void dump(struct capture *c, char tag) {
    for (long off = 0; off < c->kept; off += 48)
        hexline(tag, c->buf + off, c->kept - off < 48 ? c->kept - off : 48);
}

/* -w: print what the kernel recorded about the watched command, one C line per record. */
static void dump_watch(void) {
    static struct k36_watch_rec recs[K36_WATCH_MAX];
    char text[160];
    long n = syscall(K36_SYS_WATCH, K36_WATCH_READ, recs, (long)K36_WATCH_MAX);
    if (n < 0) {
        int len = snprintf(text, sizeof text, "watch error=%d", -errno);
        hexline('C', text, len);
        return;
    }
    long kept = n < K36_WATCH_MAX ? n : K36_WATCH_MAX;
    int len = snprintf(text, sizeof text, "watch n=%ld dropped=%ld", kept, n - kept);
    hexline('C', text, len);
    for (long i = 0; i < kept; i++) {
        struct k36_watch_rec *r = &recs[i];
        len = snprintf(text, sizeof text, "pid=%d parent=%d end=%s name=%.24s next=%.24s pipe=%u fork=%u dup=%u",
                       r->pid, r->parent, r->end == K36_WATCH_EXEC ? "exec" : "exit", r->name,
                       r->end == K36_WATCH_EXEC ? r->next : "", r->calls[K36_WATCH_PIPE],
                       r->calls[K36_WATCH_FORK], r->calls[K36_WATCH_DUP]);
        hexline('C', text, len);
    }
}

int main(int argc, char **argv) {
    long timeout_s = 10, max = 65536;
    const char *input = "/dev/null";
    int opt, watch = 0;
    while ((opt = getopt(argc, argv, "k:n:t:i:m:w")) != -1) {
        switch (opt) {
        case 'k': nonce = optarg; break;
        case 'n': id = optarg; break;
        case 't': timeout_s = atol(optarg); break;
        case 'i': input = optarg; break;
        case 'm': max = atol(optarg); break;
        case 'w': watch = 1; break;
        default: fprintf(stderr, "usage: k36run -k NONCE -n ID [-t S] [-i FILE] [-m MAX] [-w] COMMAND\n"); return 2;
        }
    }
    if (optind != argc - 1) { fprintf(stderr, "k36run: one COMMAND argument expected\n"); return 2; }
    int po[2], pe[2];
    if (pipe(po) < 0 || pipe(pe) < 0) { perror("k36run: pipe"); return 1; }
    static char obuf[1 << 16], ebuf[1 << 16];
    if (max > (long)sizeof obuf) max = sizeof obuf;
    struct capture out = { po[0], obuf, 0, 0 }, err = { pe[0], ebuf, 0, 0 };
    long t0 = now_ms();
    pid_t pid = fork();
    if (pid < 0) { perror("k36run: fork"); return 1; }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        int in = open(input, O_RDONLY);
        if (in < 0) { perror("k36run: open"); _exit(126); }
        dup2(in, 0); dup2(po[1], 1); dup2(pe[1], 2);
        if (in > 2) close(in);
        close(po[0]); close(po[1]); close(pe[0]); close(pe[1]);
        if (watch) syscall(K36_SYS_WATCH, K36_WATCH_START, 0, 0);   /* this process and all it starts */
        execl("/bin/sh", "sh", "-c", argv[optind], (char *)0);
        perror("k36run: exec /bin/sh");
        _exit(127);
    }
    setpgid(pid, pid);
    close(po[1]);
    close(pe[1]);
    fcntl(po[0], F_SETFL, O_NONBLOCK);
    fcntl(pe[0], F_SETFL, O_NONBLOCK);
    int status = 0, timed_out = 0, reaped = 0;
    long reaped_at = 0;
    /* Read the output while the command runs (a full pipe would block it), until it has
     * exited and every writer closed the pipes. Leftover processes that keep the pipes
     * open get 300 ms after the command itself exited, then they are killed. */
    while (out.fd >= 0 || err.fd >= 0 || !reaped) {
        struct pollfd pf[2];
        int n = 0;
        if (out.fd >= 0) { pf[n].fd = out.fd; pf[n].events = POLLIN; n++; }
        if (err.fd >= 0) { pf[n].fd = err.fd; pf[n].events = POLLIN; n++; }
        if (n) poll(pf, (nfds_t)n, 5);
        else sleep_ms(5);
        if (out.fd >= 0) drain(&out, max);
        if (err.fd >= 0) drain(&err, max);
        if (!reaped) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) { reaped = 1; reaped_at = now_ms(); }
        }
        long now = now_ms();
        if (!reaped && now - t0 > timeout_s * 1000) {
            timed_out = 1;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) ;
            reaped = 1;
            reaped_at = now;
        }
        if (reaped && now - reaped_at > 300) {
            kill(-pid, SIGKILL);
            if (now - reaped_at > 1000) break;      /* give up on pipes held elsewhere */
        }
    }
    long ms = (timed_out ? now_ms() : reaped_at) - t0;
    kill(-pid, SIGKILL);          /* leftovers (e.g. children a student program did not wait for) */
    while (waitpid(-1, 0, WNOHANG) > 0) ;
    char line[200];
    int len = snprintf(line, sizeof line, "@@K36G %s R %s status=%d exit=%d sig=%d timeout=%d ms=%ld\n",
                       nonce, id, status, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                       WIFSIGNALED(status) ? WTERMSIG(status) : 0, timed_out, ms);
    put(line, (size_t)len);
    dump(&out, 'O');
    dump(&err, 'E');
    if (watch) dump_watch();
    len = snprintf(line, sizeof line, "@@K36G %s Z %s %ld %ld\n", nonce, id, out.total, err.total);
    put(line, (size_t)len);
    return 0;
}
