/* Kernel-side self-test of the sleep/wake primitives that user programs cannot reach:
 * kernel threads, KTHREAD_PREEMPTIBLE, mutex + condition variable (bounded buffer),
 * wq_sleep_timeout, sched_sleep_ms, tick hooks. Runs as a kernel thread when the kernel
 * command line contains proctest=kthread, and logs one line per check. */
#include <kernel/io.h>
#include <kernel/kerrno.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/timer.h>

#define ITEMS 200
static struct mutex lock;
static struct condvar not_full, not_empty;
static int slots[4], head, count, produced, consumed_sum, done_threads;
static volatile uint64_t spins[2];
static volatile uint64_t hook_ticks;
static volatile int spin_stop;
static int fails;

static void check(int ok, const char *what) {
    kprintf("proctest: %s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) fails++;
}

static void producer(void *arg) {
    (void)arg;
    for (int i = 1; i <= ITEMS; i++) {
        mutex_lock(&lock);
        while (count == 4) cv_wait(&not_full, &lock);
        slots[(head + count++) % 4] = i;
        produced++;
        cv_signal(&not_empty);
        mutex_unlock(&lock);
        if (i % 50 == 0) sched_sleep_ms(2);
    }
    mutex_lock(&lock); done_threads++; mutex_unlock(&lock);
}

static void consumer(void *arg) {
    (void)arg;
    for (int i = 1; i <= ITEMS; i++) {
        mutex_lock(&lock);
        while (count == 0) cv_wait(&not_empty, &lock);
        consumed_sum += slots[head];
        head = (head + 1) % 4;
        count--;
        cv_signal(&not_full);
        mutex_unlock(&lock);
        if (i % 3 == 0) sched_yield_cpu();
    }
    mutex_lock(&lock); done_threads++; mutex_unlock(&lock);
}

/* Never sleeps or yields: only timer preemption lets anything else run. */
static void spinner(void *arg) {
    int idx = (int)(uint64_t)arg;
    while (!spin_stop) spins[idx]++;
}

static void hook(void) { hook_ticks++; }

static void controller(void *arg) {
    (void)arg;
    kprintf("proctest: kernel thread self-test started (pid %d)\n", proc_pid(proc_current()));
    check(sched_tick_hook_register(hook) == 0, "tick hook registered");

    check(mutex_trylock(&lock) == 1 && mutex_trylock(&lock) == 0, "mutex_trylock");
    mutex_unlock(&lock);

    uint64_t t0 = timer_ns();
    struct wait_queue wq = { 0 };
    uint64_t f = irq_save();
    int r = wq_sleep_timeout(&wq, 0, 50);
    irq_restore(f);
    uint64_t ms = (timer_ns() - t0) / 1000000;
    check(r == -ETIMEDOUT && ms >= 50 && ms < 60, "wq_sleep_timeout(50 ms)");

    uint64_t h0 = hook_ticks;
    t0 = timer_ns();
    sched_sleep_ms(100);
    ms = (timer_ns() - t0) / 1000000;
    check(ms >= 100 && ms < 110, "sched_sleep_ms(100)");
    check(hook_ticks - h0 >= 95 && hook_ticks - h0 <= 115, "tick hook called every tick");

    int p1 = kthread_create("ktest-prod", producer, 0, 0);
    int p2 = kthread_create("ktest-cons", consumer, 0, 0);
    check(p1 > 0 && p2 > 0, "kthread_create");
    for (int i = 0; i < 500 && done_threads < 2; i++) sched_sleep_ms(2);
    check(done_threads == 2 && produced == ITEMS && consumed_sum == ITEMS * (ITEMS + 1) / 2,
          "bounded buffer with mutex + condvar (200 items)");

    /* Two preemptible spinners: this (non-preemptible) thread sleeps and must still wake
     * up in time (at most a time slice per spinner late), and both spinners must make
     * progress. FIFO never preempts, so the spinners would run forever: skip there. */
    if (sched_current_policy() == &sched_policy_fifo) {
        kprintf("proctest: preemptible kthreads: skipped (fifo does not preempt)\n");
        kprintf("proctest: kernel thread self-test %s (%d failures)\n", fails ? "FAILED" : "passed", fails);
        return;
    }
    kthread_create("ktest-spin0", spinner, (void *)0, KTHREAD_PREEMPTIBLE);
    kthread_create("ktest-spin1", spinner, (void *)1, KTHREAD_PREEMPTIBLE);
    t0 = timer_ns();
    sched_sleep_ms(100);
    ms = (timer_ns() - t0) / 1000000;
    uint64_t s0 = spins[0], s1 = spins[1];
    sched_sleep_ms(50);
    spin_stop = 1;
    kprintf("proctest: slept 100 ms among two spinners, woke after %lu ms\n", ms);
    check(ms < 140, "sleeper wakes while preemptible kthreads spin");
    check(s0 > 0 && s1 > 0 && spins[0] > s0 && spins[1] > s1, "both preemptible kthreads progress");
    sched_sleep_ms(20);                 /* let the spinners exit and be freed */
    kprintf("proctest: kernel thread self-test %s (%d failures)\n", fails ? "FAILED" : "passed", fails);
}

void proc_selftest_start(void) {
    if (kthread_create("ktest", controller, 0, 0) < 0) kprintf("proctest: cannot create kthread\n");
}
