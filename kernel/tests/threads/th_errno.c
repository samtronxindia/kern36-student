/* th_errno: errno is per thread. Each thread makes a different system call fail and checks
 * that its errno keeps its own value while the others do the same, across yields and
 * preemption; the main thread's errno survives too. */
#include "thlib.h"
#include <fcntl.h>

static volatile int go;
static void *worker(void *arg) {
    int want = (int)(long)arg, bad = 0;
    while (!go) sched_yield();
    for (int i = 0; i < 20000; i++) {
        if (want == EBADF) close(-1);                       /* EBADF */
        else if (want == ENOENT) open("/no/such/file", O_RDONLY); /* ENOENT */
        else if (want == EINVAL) kill(getpid(), 999);        /* EINVAL */
        else { errno = want; }                              /* plain store */
        if (i % 64 == 0) sched_yield();
        if (errno != want) bad++;
    }
    return (void *)(long)bad;
}

int main(void) {
    int want[4] = { EBADF, ENOENT, EINVAL, 77 };
    pthread_t t[4];
    errno = 0;
    close(-1);
    CHECK(errno == EBADF, "main errno before threads %d", errno);
    for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, worker, (void *)(long)want[i]);
    errno = 1234;
    go = 1;
    for (int i = 0; i < 4; i++) {
        void *r;
        pthread_join(t[i], &r);
        CHECK(r == 0, "thread %d saw a foreign errno %ld times", i, (long)r);
    }
    CHECK(errno == 1234, "main errno after threads %d", errno);
    int *a = &errno, *b = 0;
    pthread_create(&t[0], 0, (void *(*)(void *))(void *)__errno_location, 0);
    pthread_join(t[0], (void **)&b);
    CHECK(a != b, "each thread has its own errno address (%p %p)", (void *)a, (void *)b);
    return th_done("th_errno");
}
