/* th_leak: N create/join cycles (default 10000) and 2000 detached threads must give back
 * every page: free memory (sysinfo) is the same before and after, once a warm-up has
 * filled the kernel heap's reusable caches (struct proc, VMAs). On kern36 the comparison
 * is exact; on a Linux host it is only reported. */
#include "thlib.h"
#include <sys/sysinfo.h>

static void *nothing(void *arg) { return arg; }
static sem_t done;
static void *detached(void *arg) { (void)arg; sem_post(&done); return 0; }

static unsigned long freeram(void) {
    struct sysinfo si;
    sysinfo(&si);
    return si.freeram;
}

static int cycles(long n) {
    for (long i = 0; i < n; i++) {
        pthread_t t;
        void *r;
        if (pthread_create(&t, 0, nothing, (void *)i)) return -1;
        if (pthread_join(t, &r) || (long)r != i) return -2;
    }
    return 0;
}

static int detached_cycles(long n) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    for (long i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, &a, detached, 0)) return -1;
        sem_wait(&done);
    }
    struct timespec ts = { 0, 50 * 1000000L };   /* let the last ones finish exiting */
    nanosleep(&ts, 0);
    return 0;
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 10000;
    int kern36 = strcmp(th_policy(), "linux") != 0;
    sem_init(&done, 0, 0);
    CHECK(cycles(300) == 0, "warm-up");
    CHECK(detached_cycles(300) == 0, "warm-up detached");
    unsigned long f0 = freeram();
    long t0 = now_ms();
    CHECK(cycles(n) == 0, "%ld create/join cycles", n);
    long ms = now_ms() - t0;
    unsigned long f1 = freeram();
    CHECK(detached_cycles(2000) == 0, "2000 detached threads");
    unsigned long f2 = freeram();
    NOTE("%ld create+join cycles in %ld ms (%ld us each); free memory %lu -> %lu -> %lu bytes", n, ms,
         ms * 1000 / n, f0, f1, f2);
    if (kern36) {
        CHECK(f1 == f0, "joinable threads leaked %ld bytes", (long)(f0 - f1));
        CHECK(f2 == f0, "detached threads leaked %ld bytes", (long)(f0 - f2));
    }
    return th_done("th_leak");
}
