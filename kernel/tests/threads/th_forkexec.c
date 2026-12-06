/* th_forkexec: fork and exec in a process with threads.
 *  fork: the child gets a copy of the calling thread only. The other threads (here
 *   counting in a loop) do not exist in the child: their counter stays still there. The
 *   child can use malloc and printf (the library's locks were released for it).
 *  exec from a thread that is not the main thread, while other threads run: they all end,
 *   and the new program runs as the only thread with the process's pid. */
#include "thlib.h"

static volatile long counter;
static void *count(void *arg) { (void)arg; for (;;) { counter++; if (!(counter & 1023)) sched_yield(); } return 0; }
static void *sleeper(void *arg) { (void)arg; for (;;) sleep(10); return 0; }
static char *self_path;
static pid_t proc_pid;

static void *execer(void *arg) {
    (void)arg;
    struct timespec ts = { 0, 30 * 1000000L };
    nanosleep(&ts, 0);
    char pidbuf[16];
    snprintf(pidbuf, sizeof pidbuf, "%d", proc_pid);
    char *av[] = { self_path, "execd", pidbuf, 0 };
    execv(self_path, av);
    printf("  exec failed: %s\n", strerror(errno));
    _exit(97);
}

int main(int argc, char **argv) {
    self_path = argv[0];
    if (argc == 3 && !strcmp(argv[1], "execd")) {
        /* the new image */
        int ok = getpid() == atoi(argv[2]) && gettid() == getpid();
        printf("  after exec from a thread: pid %d (was %s), tid %d\n", getpid(), argv[2], gettid());
        return ok ? 42 : 43;
    }
    pthread_t t1, t2;
    pthread_create(&t1, 0, count, 0);
    pthread_create(&t2, 0, sleeper, 0);
    struct timespec ts = { 0, 30 * 1000000L };
    nanosleep(&ts, 0);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        long c0 = counter;
        struct timespec t = { 0, 100 * 1000000L };
        nanosleep(&t, 0);
        long c1 = counter;
        char *p = malloc(1000);
        int n = snprintf(p, 1000, "child: counter %ld -> %ld", c0, c1);
        printf("  %s\n", p);
        free(p);
        _exit(c0 == c1 && n > 0 ? 0 : 1);
    }
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork: the child has only the calling thread (%#x)", st);
    long c = counter;
    nanosleep(&ts, 0);
    CHECK(counter > c, "the parent's counting thread goes on");

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        proc_pid = getpid();
        pthread_t a, b, e;
        pthread_create(&a, 0, count, 0);
        pthread_create(&b, 0, sleeper, 0);
        pthread_create(&e, 0, execer, 0);
        for (;;) pause();
    }
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "exec from a thread: status %#x", st);
    return th_done("th_forkexec");
}
