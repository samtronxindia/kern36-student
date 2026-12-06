/* th_pipe: a thread blocked in read() on an empty pipe sleeps in the kernel while the
 * other threads keep running (one CPU: they get it), and wakes up when data arrives. */
#include "thlib.h"
static int fd[2];
static volatile long work;
static volatile int stop;
static char got[16];
static long blocked_ms;
static void *reader(void *arg) {
    (void)arg;
    long t0 = now_ms();
    ssize_t n = read(fd[0], got, sizeof got - 1);
    blocked_ms = now_ms() - t0;
    return (void *)n;
}
static void *worker(void *arg) { (void)arg; while (!stop) work++; return 0; }
int main(void) {
    pipe(fd);
    pthread_t r, w;
    pthread_create(&r, 0, reader, 0);
    pthread_create(&w, 0, worker, 0);
    struct timespec ts = { 0, 300 * 1000000L };
    long w0 = work;
    nanosleep(&ts, 0);
    long w1 = work;
    CHECK(w1 > w0, "the worker ran while the reader was blocked (%ld -> %ld)", w0, w1);
    write(fd[1], "hello", 5);
    void *n;
    pthread_join(r, &n);
    stop = 1;
    pthread_join(w, 0);
    CHECK((long)n == 5 && !strcmp(got, "hello"), "read %ld bytes '%s'", (long)n, got);
    CHECK(blocked_ms >= 290, "the reader was blocked %ld ms", blocked_ms);
    NOTE("reader blocked %ld ms in read() while the worker counted to %ld", blocked_ms, work);
    return th_done("th_pipe");
}
