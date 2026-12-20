/* thread-deadlock - two threads, two mutexes, taken in opposite orders (undone at 3 s)
 *
 *   thread-deadlock          deadlock: T1 takes lock_a then lock_b, T2 lock_b then lock_a
 *   thread-deadlock -f       fixed: both take lock_a first (a lock ORDER), no deadlock
 *
 * What it shows: OSTEP chapter 32 (Figure 32.4 and "circular wait"). Each thread holds one
 * mutex and waits for the one the other holds: a cycle, so neither can ever continue. The
 * four conditions of deadlock are all here: mutual exclusion, hold-and-wait, no
 * preemption (nobody takes a mutex away), circular wait. Breaking the cycle with a global
 * order (-f) removes it. It is safe: the threads wait with pthread_mutex_timedlock (T1 for
 * 3 s, T2 for 4 s): T1 gives up and releases its mutex, which lets T2 finish, and the
 * program reports the deadlock, so the machine is never stuck.
 *
 * Run it under:   lockwatch /usr/demo/thread-deadlock        then   lockwatch /usr/demo/thread-deadlock -f
 *                 ps -L in a second console during the 3 s: both threads S (sleeping)
 * Point at: "must WAIT for mutex lock_b" and "must WAIT for mutex lock_a", then 3 s of
 * silence (nobody can wake anybody), then "stops waiting ... the time-out expired": that
 * thread releases its mutex, which wakes the other one. With -f one thread waits a
 * little and is woken by the other's unlock. */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock_a = PTHREAD_MUTEX_INITIALIZER, lock_b = PTHREAD_MUTEX_INITIALIZER;
static int fixed;
static int gave_up;
static volatile int waiting;            /* threads blocked on their second mutex now */

struct job { const char *name; pthread_mutex_t *first, *second; const char *n1, *n2; int timeout_s; };

static void *worker(void *arg) {
    struct job *j = arg;
    pthread_mutex_lock(j->first);
    printf("%s: holds %s\n", j->name, j->n1);
    struct timespec pause_ = { 0, 100 * 1000000L };   /* let the other take its first lock */
    nanosleep(&pause_, NULL);
    printf("%s: now wants %s\n", j->name, j->n2);
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += j->timeout_s;
    __atomic_add_fetch(&waiting, 1, __ATOMIC_SEQ_CST);
    int r = pthread_mutex_timedlock(j->second, &dl);
    int both = __atomic_fetch_sub(&waiting, 1, __ATOMIC_SEQ_CST) == 2;
    if (r == ETIMEDOUT) {
        printf("%s: waited %d s for %s%s; giving up and releasing %s\n", j->name, j->timeout_s, j->n2,
               both ? ", while the other thread waits for the mutex I hold: DEADLOCK" : "", j->n1);
        gave_up += both ? 2 : 1;
    } else {
        printf("%s: got %s, working, done\n", j->name, j->n2);
        pthread_mutex_unlock(j->second);
    }
    pthread_mutex_unlock(j->first);
    return NULL;
}

int main(int argc, char **argv) {
    fixed = argc > 1 && !strcmp(argv[1], "-f");
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* T1 gives up after 3 s, T2 would wait 4 s: T1's release then wakes T2 (with equal
     * time-outs both would expire on the same timer tick). */
    struct job j1 = { "T1", &lock_a, &lock_b, "lock_a", "lock_b", 3 };
    struct job j2 = { "T2", &lock_b, &lock_a, "lock_b", "lock_a", 4 };
    if (fixed) { j2.first = &lock_a; j2.second = &lock_b; j2.n1 = "lock_a"; j2.n2 = "lock_b"; }
    printf("%s\n", fixed ? "both threads take lock_a, then lock_b (a fixed order)"
                         : "T1 takes lock_a then lock_b; T2 takes lock_b then lock_a");
    pthread_t t1, t2;
    pthread_create(&t1, NULL, worker, &j1);
    pthread_create(&t2, NULL, worker, &j2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    if (gave_up >= 2)
        printf("DEADLOCK: each thread held one mutex and waited for the other's. After the time-out one "
               "gave up and released its mutex, which let the other finish\n");
    else if (gave_up) printf("a thread timed out\n");
    else printf("no deadlock: the lock order prevents the cycle\n");
    return 0;
}
