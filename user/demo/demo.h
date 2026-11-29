/* demo.h - small helpers shared by the lecture demos in /usr/demo (sources user/demo/,
 * installed with this header in /usr/demo/src/). Each demo is one C file; read its
 * comment block first: what it shows, the OSTEP chapter, what to run it under.
 *
 * Named jobs: a demo that starts several jobs gives each a NAME (A, B, hog, editor ...)
 * that ps, narrate and schedwatch show instead of the demo's own name. A process's name in
 * kern36 is the last part of the path it was started from (execve), so job_spawn() makes a
 * symbolic link /tmp/.demo-UID/NAME to the demo's own program and has the child execute
 * it with "--job" arguments; main() hands those to the demo's job function. If the link
 * cannot be made, the job simply runs in the forked child under the demo's name. */
#ifndef DEMO_H
#define DEMO_H
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Milliseconds of CPU time used by this process. */
static inline long demo_cpu_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* Milliseconds since boot (wall clock). */
static inline long demo_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* Use ms milliseconds of CPU time (a CPU-bound job: it never blocks). */
static inline void demo_burn(long ms) {
    long start = demo_cpu_ms();
    while (demo_cpu_ms() - start < ms) ;
}

/* Sleep ms milliseconds (the process blocks: it leaves the ready queue). */
static inline void demo_sleep(long ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) < 0 && errno == EINTR) ;
}

/* The demo's own program file: argv[0] if it is a path, else /usr/demo/NAME. */
static const char *demo_self;
static inline void demo_init(int argc, char **argv, const char *name) {
    (void)argc;
    static char buf[128];
    if (strchr(argv[0], '/')) demo_self = argv[0];
    else { snprintf(buf, sizeof buf, "/usr/demo/%s", name); demo_self = buf; }
}

/* Start a child process called `name` that runs job(argv) with argv = { a1, a2, NULL }
 * (the demo's main passes "--job" arguments to its job function). Returns the pid. */
static inline pid_t demo_spawn(const char *name, int (*job)(char **argv), const char *a1, const char *a2) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(1); }
    if (pid > 0) return pid;
    char dir[64], link[128];
    snprintf(dir, sizeof dir, "/tmp/.demo-%d", (int)getuid());
    snprintf(link, sizeof link, "%s/%s", dir, name);
    mkdir(dir, 0700);
    unlink(link);
    if (symlink(demo_self, link) == 0) {
        char *av[] = { (char *)name, "--job", (char *)a1, (char *)a2, NULL };
        execv(link, av);
    }
    char *jv[] = { (char *)a1, (char *)a2, NULL };     /* no link: run here, unnamed */
    _exit(job(jv));
}

/* In main(): if this process is a job started by demo_spawn, run it and exit. */
#define DEMO_JOB_DISPATCH(argc, argv, job) \
    do { if ((argc) >= 3 && !strcmp((argv)[1], "--job")) return job((argv) + 2); } while (0)

/* Wait for all children. */
static inline void demo_wait_all(void) {
    int st;
    while (wait(&st) > 0) ;
}

/* Turnaround as the JOBS see it. The parent cannot measure it: under FIFO the parent is
 * itself queued behind its jobs and returns from wait() only after all of them. So the
 * parent calls demo_clock_start() before it starts the jobs (time 0, inherited through
 * exec in the environment), each job calls demo_done(name) when it finishes, which prints
 * its turnaround and sends it to the parent through a pipe, and demo_average() collects
 * them after demo_wait_all(). */
static int demo_fds[2] = { -1, -1 };
static inline void demo_clock_start(void) {
    char b[32];
    snprintf(b, sizeof b, "%ld", demo_now_ms());
    setenv("DEMO_T0", b, 1);
    if (pipe(demo_fds) == 0) {
        snprintf(b, sizeof b, "%d", demo_fds[1]);
        setenv("DEMO_FD", b, 1);
    }
}
static inline long demo_done(const char *name) {
    const char *t0 = getenv("DEMO_T0"), *fd = getenv("DEMO_FD");
    long t = t0 ? demo_now_ms() - atol(t0) : -1;
    printf("  %s (pid %d) finished at %ld ms\n", name, (int)getpid(), t);
    fflush(stdout);
    if (fd) { char b[24]; int n = snprintf(b, sizeof b, "%ld\n", t); write(atoi(fd), b, (size_t)n); }
    return t;
}
static inline void demo_average(const char *what) {
    if (demo_fds[0] < 0) return;
    close(demo_fds[1]);
    char buf[512];
    ssize_t n = read(demo_fds[0], buf, sizeof buf - 1);
    close(demo_fds[0]);
    if (n <= 0) return;
    buf[n] = 0;
    long sum = 0, k = 0;
    for (char *s = buf; *s; s++) if (s == buf || s[-1] == '\n') { sum += atol(s); k++; }
    if (k) printf("average %s %ld ms over %ld jobs (all arrived at 0 ms)\n", what, sum / k, k);
}
#endif
