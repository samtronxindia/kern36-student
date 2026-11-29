/* workload - run a set of jobs and report how the scheduler ran them (lab 4).
 *
 *   workload [-p] JOB...          JOB = NAME:RUN[@ARRIVE][,io=BURST/SLEEP][,yield=Y]
 *
 *   NAME     a short name (A, B, hog, ...; at most 8 characters)
 *   RUN      milliseconds of CPU time the job needs
 *   @ARRIVE  when it arrives, in ms after the start (default 0)
 *   io=B/S   an interactive job: run B ms of CPU, then sleep S ms (like waiting for a key
 *            press or a disk), again and again until RUN ms of CPU are used
 *   yield=Y  give the CPU away voluntarily (sched_yield) after every Y ms of CPU
 *   -p       also sample every job's scheduler priority (ps's PRI) every 10 ms
 *
 * Each job is a child process that burns CPU (measured with CLOCK_PROCESS_CPUTIME_ID).
 * Jobs arriving at 0 are released in the order given, so under FIFO they run in that
 * order. The kernel's scheduling trace (k36_schedtrace, one sample per 1 ms timer tick)
 * records who was on the CPU, and the result is printed in a simple text format that
 * `schedviz` draws as a Gantt chart (`workload A:100 B:100 | schedviz`):
 *
 *   job NAME pid PID arrive MS run MS io BURST/SLEEP
 *   seg START LEN WHO          WHO: a job name, "-" another process, "." idle
 *   prio MS NAME=LEVEL ...      (with -p)
 *   io NAME wakeups N avg_late_us U max_late_us M
 *   result NAME arrive A first F done D response R turnaround T
 *   average response R turnaround T
 *
 * All times are milliseconds since the jobs were released (time 0). Definitions (OSTEP
 * ch. 7): turnaround = completion - arrival; response = first run - arrival. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <k36.h>
#include <k36_labs.h>

#define MAX_JOBS 16
#define MAX_SEGS 8192
#define MAX_PRIO_SAMPLES 2000

struct job {
    char name[9];
    long run, arrive, burst, sleep, yield;  /* ms */
    pid_t pid;
    int gate[2];                        /* pipe the parent writes to release the job */
};

struct shared {                         /* written by the jobs, read by the parent */
    long t0_ms;
    long wakeups[MAX_JOBS], late_sum_us[MAX_JOBS], late_max_us[MAX_JOBS];
};

static struct job jobs[MAX_JOBS];
static int njobs;
static struct shared *sh;

static long mono_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

static long cpu_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void sleep_us(long us) {
    struct timespec t = { us / 1000000, (us % 1000000) * 1000 };
    while (nanosleep(&t, &t) < 0 && errno == EINTR)
        ;
}

static void usage(void) {
    fprintf(stderr, "usage: workload [-p] NAME:RUN[@ARRIVE][,io=BURST/SLEEP][,yield=Y]...\n");
    exit(2);
}

static void parse_job(const char *spec, struct job *j) {
    const char *colon = strchr(spec, ':');
    if (!colon || colon == spec || colon - spec > 8) usage();
    memset(j, 0, sizeof *j);
    memcpy(j->name, spec, (size_t)(colon - spec));
    char *end;
    j->run = strtol(colon + 1, &end, 10);
    if (end == colon + 1 || j->run <= 0) usage();
    if (*end == '@') {
        j->arrive = strtol(end + 1, &end, 10);
        if (j->arrive < 0) usage();
    }
    while (*end) {
        if (strncmp(end, ",io=", 4) == 0) {
            j->burst = strtol(end + 4, &end, 10);
            if (*end != '/') usage();
            j->sleep = strtol(end + 1, &end, 10);
            if (j->burst <= 0 || j->sleep <= 0) usage();
        } else if (strncmp(end, ",yield=", 7) == 0) {
            j->yield = strtol(end + 7, &end, 10);
            if (j->yield <= 0) usage();
        } else {
            usage();
        }
    }
}

/* The job itself, in the child. */
static void run_job(int i) {
    struct job *j = &jobs[i];
    char c;
    for (int k = 0; k < njobs; k++)             /* keep only our own gate */
        if (k != i) { close(jobs[k].gate[0]); close(jobs[k].gate[1]); }
    close(j->gate[1]);
    while (read(j->gate[0], &c, 1) < 0 && errno == EINTR)
        ;
    if (j->arrive > 0) {                        /* sleep until time 0 + arrive */
        long wait_us = (sh->t0_ms + j->arrive) * 1000L - k36_uptime_ms() * 1000L;
        if (wait_us > 0) sleep_us(wait_us);
    }
    long start = cpu_ms();
    while (cpu_ms() - start < j->run) {
        if (j->yield) {
            long y0 = cpu_ms();
            while (cpu_ms() - y0 < j->yield && cpu_ms() - start < j->run)
                ;
            syscall(24);                /* sched_yield(): back to the ready queue */
            continue;
        }
        if (j->burst) {
            long b0 = cpu_ms();
            while (cpu_ms() - b0 < j->burst && cpu_ms() - start < j->run)
                ;
            if (cpu_ms() - start >= j->run) break;
            long before = mono_us();
            sleep_us(j->sleep * 1000);
            long late = mono_us() - before - j->sleep * 1000;
            if (late < 0) late = 0;
            sh->wakeups[i]++;
            sh->late_sum_us[i] += late;
            if (late > sh->late_max_us[i]) sh->late_max_us[i] = late;
        }
    }
    _exit(0);
}

static int job_of_pid(int pid) {
    for (int i = 0; i < njobs; i++)
        if (jobs[i].pid == pid) return i;
    return -1;
}

static int prio_of(pid_t pid) {
    struct k36_procinfo pi;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++)
        if (pi.pid == pid) return pi.priority;
    return -1;
}

int main(int argc, char **argv) {
    int sample = 0, a = 1;
    if (a < argc && strcmp(argv[a], "-p") == 0) { sample = 1; a++; }
    if (a >= argc) usage();
    for (; a < argc; a++) {
        if (njobs == MAX_JOBS) usage();
        parse_job(argv[a], &jobs[njobs++]);
    }
    if (k36_schedtrace(K36_TRACE_STOP, 0, 0) < 0) {
        fprintf(stderr, "workload: the kernel has no scheduling trace (k36_schedtrace: %s)\n", strerror(errno));
        return 1;
    }
    sh = mmap(0, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) { perror("workload: mmap"); return 1; }
    memset(sh, 0, sizeof *sh);
    for (int i = 0; i < njobs; i++)
        if (pipe(jobs[i].gate) < 0) { perror("workload: pipe"); return 1; }
    fflush(stdout);
    for (int i = 0; i < njobs; i++) {
        jobs[i].pid = fork();
        if (jobs[i].pid < 0) { perror("workload: fork"); return 1; }
        if (jobs[i].pid == 0) run_job(i);
        close(jobs[i].gate[0]);
    }
    /* Time 0 is a little in the future, so that jobs arriving later can be told about it
     * and go to sleep before anything starts. */
    sh->t0_ms = k36_uptime_ms() + 20;
    for (int i = 0; i < njobs; i++)
        if (jobs[i].arrive > 0) write(jobs[i].gate[1], "g", 1);
    long wait_us = sh->t0_ms * 1000L - k36_uptime_ms() * 1000L;
    if (wait_us > 0) sleep_us(wait_us);
    k36_schedtrace(K36_TRACE_START, 0, 0);
    long t0 = k36_uptime_ms();
    for (int i = 0; i < njobs; i++)            /* release jobs arriving at 0, in order */
        if (jobs[i].arrive == 0) write(jobs[i].gate[1], "g", 1);
    for (int i = 0; i < njobs; i++) close(jobs[i].gate[1]);

    static char prio_lines[MAX_PRIO_SAMPLES][16 * 14];
    int nprio = 0, left = njobs;
    int done[MAX_JOBS] = { 0 };
    while (left > 0) {
        if (sample) {
            int st;
            pid_t r;
            while ((r = waitpid(-1, &st, WNOHANG)) > 0) {
                int i = job_of_pid(r);
                if (i >= 0 && !done[i]) { done[i] = 1; left--; }
            }
            if (left == 0) break;
            if (nprio < MAX_PRIO_SAMPLES) {
                char *p = prio_lines[nprio++];
                p += sprintf(p, "prio %ld", k36_uptime_ms() - t0);
                for (int i = 0; i < njobs; i++)
                    if (!done[i]) p += sprintf(p, " %s=%d", jobs[i].name, prio_of(jobs[i].pid));
            }
            sleep_us(10000);
        } else {
            int st;
            pid_t r = waitpid(-1, &st, 0);
            if (r < 0 && errno != EINTR) break;
            int i = job_of_pid(r);
            if (i >= 0 && !done[i]) { done[i] = 1; left--; }
        }
    }
    k36_schedtrace(K36_TRACE_STOP, 0, 0);
    static struct k36_sched_seg segs[MAX_SEGS];
    long n = k36_schedtrace(K36_TRACE_READ, segs, MAX_SEGS);
    if (n > MAX_SEGS) n = MAX_SEGS;

    printf("# workload: %d jobs, trace of %ld segments\n", njobs, n);
    for (int i = 0; i < njobs; i++)
        printf("job %s pid %d arrive %ld run %ld io %ld/%ld\n", jobs[i].name, (int)jobs[i].pid,
               jobs[i].arrive, jobs[i].run, jobs[i].burst, jobs[i].sleep);
    long first[MAX_JOBS], last[MAX_JOBS];
    for (int i = 0; i < njobs; i++) first[i] = last[i] = -1;
    for (long k = 0; k < n; k++) {
        long start = (long)segs[k].start_ms - t0;
        int i = job_of_pid(segs[k].pid);
        const char *who = i >= 0 ? jobs[i].name : segs[k].pid == 0 ? "." : "-";
        printf("seg %ld %u %s\n", start, segs[k].len_ms, who);
        if (i >= 0) {
            if (first[i] < 0 && start + (long)segs[k].len_ms > jobs[i].arrive)
                first[i] = start > jobs[i].arrive ? start : jobs[i].arrive;
            last[i] = start + segs[k].len_ms;
        }
    }
    for (int k = 0; k < nprio; k++)
        printf("%s\n", prio_lines[k]);
    long rsum = 0, tsum = 0;
    for (int i = 0; i < njobs; i++) {
        if (jobs[i].burst)
            printf("io %s wakeups %ld avg_late_us %ld max_late_us %ld\n", jobs[i].name, sh->wakeups[i],
                   sh->wakeups[i] ? sh->late_sum_us[i] / sh->wakeups[i] : 0, sh->late_max_us[i]);
        long resp = first[i] < 0 ? -1 : first[i] - jobs[i].arrive;
        long turn = last[i] < 0 ? -1 : last[i] - jobs[i].arrive;
        rsum += resp;
        tsum += turn;
        printf("result %s arrive %ld first %ld done %ld response %ld turnaround %ld\n", jobs[i].name,
               jobs[i].arrive, first[i], last[i], resp, turn);
    }
    printf("average response %ld.%ld turnaround %ld.%ld\n", rsum / njobs, (rsum * 10 / njobs) % 10,
           tsum / njobs, (tsum * 10 / njobs) % 10);
    return 0;
}
