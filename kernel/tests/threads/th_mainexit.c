/* th_mainexit: main ends with pthread_exit and stdout is a pipe (fully buffered). When the
 * last thread ends, the process must exit as if by exit(0): stdio is flushed (POSIX; review
 * finding 4: the output was lost). Cases: the last remaining thread printed; main printed
 * and then called pthread_exit with no other thread at all; a detached thread is last. */
#include "thlib.h"

static void *late(void *a) {
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, 0);
    printf("%s\n", (const char *)a);
    return 0;
}

static int child(int k) {
    if (k == 0) { pthread_t t; pthread_create(&t, 0, late, "worker output, no fflush"); pthread_exit(0); }
    if (k == 1) { printf("main output, then pthread_exit with no thread\n"); pthread_exit(0); }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    printf("main says hello; ");
    pthread_create(&t, &a, late, "the detached thread is last");
    pthread_exit(0);
}

int main(void) {
    static const char *want[3] = { "worker output, no fflush", "main output, then pthread_exit with no thread",
                                   "main says hello; the detached thread is last" };
    for (int k = 0; k < 3; k++) {
        int p[2];
        pipe(p);
        fflush(stdout);
        pid_t c = fork();
        if (c == 0) {
            dup2(p[1], 1);
            close(p[0]);
            close(p[1]);
            child(k);
        }
        close(p[1]);
        char buf[256] = "";
        size_t n = 0;
        ssize_t r;
        while (n < sizeof buf - 1 && (r = read(p[0], buf + n, sizeof buf - 1 - n)) > 0) n += (size_t)r;
        buf[n] = 0;
        close(p[0]);
        int st;
        waitpid(c, &st, 0);
        CHECK(strstr(buf, want[k]) && WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "case %d: got %zu bytes \"%s\", status %#x", k, n, buf, st);
    }
    return th_done("th_mainexit");
}
