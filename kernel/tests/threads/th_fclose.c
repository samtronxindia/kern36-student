/* th_fclose: one thread closes a stream (fclose) while another is blocked reading it
 * (fgets); then a line arrives. The reader finishes its line, fclose then closes, and the
 * process can still join, exit() (which flushes every stream: it needs the stream list's
 * lock) and fork. Review 2, finding 1: after a read returned, the reader waited for the
 * stream list's lock while holding the stream's lock, and fclose holds them in the other
 * order: a deadlock that then blocked exit, fork, fopen and fclose for ever.
 *   9  a pipe stream (fdopen), then join   10  stdin, then join
 *   11 a pipe stream, then exit(0)         12 stdin, then fork and exit(0)
 * (closing a stream that another thread is still using is undefined in POSIX; the point is
 * that the C library itself must not deadlock: before 12b3da2 all four finished.) */
#include "thlib.h"

static FILE *g;
static void *rdr(void *a) { (void)a; char b[64]; fgets(b, sizeof b, g); return 0; }
static void *closer(void *a) { (void)a; fclose(g); return 0; }
static void msleep(long ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000L }; nanosleep(&t, 0); }
static int wait_ms(pid_t p, int *st, long ms) {
    long t0 = now_ms();
    pid_t w;
    while ((w = waitpid(p, st, WNOHANG)) == 0 && now_ms() - t0 < ms) msleep(10);
    return w == p;
}

int main(void) {
    for (int which = 9; which <= 12; which++) {
        int p[2];
        pipe(p);
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) {
            if (which == 10 || which == 12) { dup2(p[0], 0); close(p[0]); g = stdin; }
            else g = fdopen(p[0], "r");
            pthread_t tr, tc;
            pthread_create(&tr, 0, rdr, 0);
            msleep(100);
            pthread_create(&tc, 0, closer, 0);
            msleep(100);
            write(p[1], "line\n", 5);
            if (which == 11) { msleep(200); exit(0); }
            if (which == 12) { msleep(200); pid_t f = fork(); if (f == 0) _exit(0); waitpid(f, 0, 0); exit(0); }
            pthread_join(tr, 0);
            pthread_join(tc, 0);
            exit(0);
        }
        close(p[0]);
        int st = 0, died = wait_ms(c, &st, 3000);
        CHECK(died && WIFEXITED(st) && WEXITSTATUS(st) == 0, "case %d: fclose while another thread waits in fgets: %s %#x",
              which, died ? "finished" : "DEADLOCK", st);
        if (!died) { kill(c, SIGKILL); waitpid(c, &st, 0); }
        close(p[1]);
    }
    return th_done("th_fclose");
}
