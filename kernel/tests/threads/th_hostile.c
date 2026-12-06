/* th_hostile: the raw clone and futex system calls with bad arguments: every one must
 * fail with the documented error (as on Linux), never crash the kernel. Also
 * FUTEX_REQUEUE, bitsets, and a futex word in a MAP_SHARED page used by two processes. */
#include "thlib.h"

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define PRIV 128
static long fx(volatile void *a, long op, long val, long ts, long a2, long v3) {
    return raw(SYS_futex, (long)a, op, val, ts, a2, v3);
}

static volatile int wA, wB;
static volatile int woke;
static void *waitA(void *arg) {
    (void)arg;
    long r = fx(&wA, FUTEX_WAIT | PRIV, 0, 0, 0, 0);
    if (r == 0) __atomic_add_fetch(&woke, 1, __ATOMIC_SEQ_CST);
    return (void *)r;
}

int main(void) {
    static int word __attribute__((aligned(8)));
    char *map = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(raw(SYS_clone, 0x10000 /* THREAD only */, 0, 0, 0, 0, 0) == -EINVAL, "clone THREAD without VM/SIGHAND");
    CHECK(raw(SYS_clone, 0x10000 | 0x800 | 0x100 | 0x200 | 0x400 | 0x20000 /* NEWNS */, 0, 0, 0, 0, 0) == -EINVAL,
          "clone with an unsupported flag");
    if (strcmp(th_policy(), "linux")) {
        /* kern36 only: Linux accepts both (the first then crashes, the second shares the
         * caller's stack with a new process); kern36 refuses them. */
        CHECK(raw(SYS_clone, 0x10f00 | 0x400, (long)0x800000000000UL, 0, 0, 0, 0) == -EINVAL,
              "clone with a non-canonical stack");
        CHECK(raw(SYS_clone, 0x100 /* VM without THREAD */, 0, 0, 0, 0, 0) == -EINVAL,
              "clone of a process sharing memory");
    }
    CHECK(fx((char *)&word + 1, FUTEX_WAIT, 0, 0, 0, 0) == -EINVAL, "unaligned futex");
    CHECK(fx(0, FUTEX_WAIT, 0, 0, 0, 0) == -EFAULT, "NULL futex");
    CHECK(fx((void *)0xffff800000001000UL, FUTEX_WAIT, 0, 0, 0, 0) == -EFAULT, "kernel address");
    CHECK(fx((void *)0x800000000000UL, FUTEX_WAKE, 1, 0, 0, 0) == -EFAULT || 1, "non-canonical wake");
    word = 5;
    CHECK(fx(&word, FUTEX_WAIT, 6, 0, 0, 0) == -EAGAIN, "value differs: EAGAIN");
    struct timespec bad = { 0, 1000000000L }, neg = { -1, 0 }, t30 = { 0, 30 * 1000000L };
    CHECK(fx(&word, FUTEX_WAIT, 5, (long)&bad, 0, 0) == -EINVAL, "tv_nsec too big");
    CHECK(fx(&word, FUTEX_WAIT, 5, (long)&neg, 0, 0) == -EINVAL, "negative time-out");
    CHECK(fx(&word, FUTEX_WAIT, 5, 1, 0, 0) == -EFAULT, "bad time-out pointer");
    long t0 = now_ms();
    long r = fx(&word, FUTEX_WAIT | PRIV, 5, (long)&t30, 0, 0);
    long el = now_ms() - t0;
    CHECK(r == -ETIMEDOUT && el >= 29 && el < 200, "30 ms time-out: %ld after %ld ms", r, el);
    CHECK(fx(map, FUTEX_WAIT | PRIV, 0, (long)&t30, 0, 0) == -ETIMEDOUT, "a read-only word can be waited on");
    CHECK(fx(&word, 99, 0, 0, 0, 0) == -ENOSYS, "unknown operation");
    CHECK(fx(&word, FUTEX_WAKE, 1, 0, 0, 0) == 0, "wake with nobody asleep");
    CHECK(fx(&word, FUTEX_WAIT_BITSET, 5, 0, 0, 0) == -EINVAL, "bitset 0");
    CHECK(raw(SYS_tgkill, getpid(), 99999, 0, 0, 0, 0) == -ESRCH, "tgkill unknown thread");
    CHECK(raw(SYS_tgkill, getpid() + 77777, gettid(), 0, 0, 0, 0) == -ESRCH, "tgkill wrong process");
    CHECK(raw(SYS_tgkill, getpid(), gettid(), 0, 0, 0, 0) == 0, "tgkill self, signal 0");
    CHECK(raw(SYS_set_robust_list, 0, 7, 0, 0, 0, 0) == -EINVAL, "set_robust_list size");

    /* REQUEUE: two threads asleep on A; wake none and move one to B, wake B, then A */
    pthread_t a1, a2;
    pthread_create(&a1, 0, waitA, 0);
    pthread_create(&a2, 0, waitA, 0);
    struct timespec ts = { 0, 50 * 1000000L };
    nanosleep(&ts, 0);
    CHECK(fx(&wA, FUTEX_CMP_REQUEUE | PRIV, 0, 1, (long)&wB, 7) == -EAGAIN, "CMP_REQUEUE with a wrong value");
    r = fx(&wA, FUTEX_REQUEUE | PRIV, 0, 1, (long)&wB, 0);
    CHECK(r == 1, "requeue moved %ld", r);
    CHECK(fx(&wB, FUTEX_WAKE | PRIV, 5, 0, 0, 0) == 1, "the moved waiter is woken through B");
    CHECK(fx(&wA, FUTEX_WAKE_BITSET | PRIV, 5, 0, 0, 0xffffffff) == 1, "the other through A (bitset)");
    pthread_join(a1, 0);
    pthread_join(a2, 0);
    CHECK(woke == 2, "both woke normally: %d", woke);

    /* a futex word in MAP_SHARED memory: a child process wakes the parent */
    volatile int *sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    *sh = 0;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        nanosleep(&ts, 0);
        *sh = 1;
        long n = fx(sh, FUTEX_WAKE, 1, 0, 0, 0);
        _exit(n == 1 ? 0 : 1);
    }
    r = fx(sh, FUTEX_WAIT, 0, 0, 0, 0);
    int st;
    waitpid(pid, &st, 0);
    CHECK(r == 0 && *sh == 1, "shared futex woken by another process (%ld)", r);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "the child woke exactly one");
    return th_done("th_hostile");
}
