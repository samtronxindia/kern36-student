/* sync-race - two processes, one counter: updates get LOST
 *
 *   sync-race [-l] [-n COUNT]       default: 2 processes x 10 increments, no lock
 *
 * What it shows: OSTEP chapter 26 (a race condition) and 28 (a lock). This demo uses
 * processes, not threads (thread-race is the same race with real pthreads): the "threads"
 * here are two processes that share one page (mmap MAP_SHARED after
 * fork). Each increment is written as three steps: read the counter, give the CPU away
 * (sched_yield: "the timer fires right here"), write value+1. Without a lock both
 * processes read the same old value and one update is lost. With -l the three steps are
 * a critical section guarded by a lock built from a pipe: the lock is ONE byte in the
 * pipe; lock = read that byte (a reader of an empty pipe sleeps), unlock = write it back.
 *
 * Run it under:   lockwatch /usr/demo/sync-race -l      (who waits for whom, who is woken)
 *                 strace -f /usr/demo/sync-race -l      (the read and write calls of the lock)
 * Point at: without -l the total is below 2 x COUNT. With -l each process that finds the
 * pipe empty is shown BLOCKING and later continuing: that is a lock being contended, and
 * the total is always right. (In the kernel, the same lock is struct mutex; the pipe
 * stands in for it because user programs have no kernel mutex.) */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/wait.h>

static int tok[2];                      /* the lock: one byte in this pipe */

static void lock(void) { char c; if (read(tok[0], &c, 1) != 1) _exit(3); }
static void unlock(void) { if (write(tok[1], "x", 1) != 1) _exit(3); }

int main(int argc, char **argv) {
    int use_lock = 0, n = 10, c;
    while ((c = getopt(argc, argv, "ln:")) != -1) {
        if (c == 'l') use_lock = 1;
        else if (c == 'n') n = atoi(optarg);
        else { fprintf(stderr, "usage: sync-race [-l] [-n COUNT]\n"); return 2; }
    }
    if (n < 1) n = 1;
    volatile long *counter = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (counter == MAP_FAILED || pipe(tok) < 0) { perror("sync-race"); return 1; }
    *counter = 0;
    if (use_lock) unlock();             /* the lock starts free: the byte is in the pipe */
    printf("2 processes each add 1 to a shared counter %d times%s\n", n, use_lock ? ", with a lock" : ", without a lock");
    fflush(stdout);
    pid_t kid[2];
    for (int i = 0; i < 2; i++) {
        kid[i] = fork();
        if (kid[i] < 0) { perror("fork"); return 1; }
        if (kid[i] == 0) {
            for (int k = 0; k < n; k++) {
                if (use_lock) lock();
                long v = *counter;      /* 1. read */
                syscall(SYS_sched_yield); /* 2. "the timer interrupt arrives here" */
                *counter = v + 1;       /* 3. write */
                if (use_lock) unlock();
            }
            _exit(0);
        }
    }
    int st;
    waitpid(kid[0], &st, 0);
    waitpid(kid[1], &st, 0);
    printf("counter = %ld, expected %d: %s\n", *counter, 2 * n,
           *counter == 2 * n ? "no update lost" : "updates were LOST (a race condition)");
    return 0;
}
