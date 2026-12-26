/* th_run: the init program of the thread tests (kernel/tests/threads/run.sh). It runs
 * every test of the selected scheduling policy as a child, prints one
 *     THRTEST PASS name (ms)   or   THRTEST FAIL name (why)
 * line each, then "THRTEST SUMMARY ..." and powers the machine off. argv[1] (from the
 * "#!/ttest/th_run POLICY [TESTS]" script) is the policy, optionally followed by the
 * only tests to run. Tests run with THTEST_SCHED=policy in their environment. */
#include "thlib.h"
#include <fcntl.h>
#include <sys/reboot.h>
#include <sys/sysinfo.h>

struct test {
    const char *name, *arg, *env;
    int timeout_s;
    const char *policies;
    int kind;                       /* 0 program, 1 shell status, 2 ps -L */
};
static const struct test tests[] = {
    { "th_create", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_errno", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_race", 0, 0, 120, "rr fifo mlfq", 0 },
    { "th_mutex", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_cond", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_sem", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_prodcons", 0, 0, 120, "rr fifo mlfq", 0 },
    { "th_exit", 0, 0, 60, "rr mlfq", 0 },
    { "th_segv", 0, 0, 30, "rr fifo mlfq", 1 },
    { "th_forkexec", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_pipe", 0, 0, 60, "rr mlfq", 0 },
    { "th_signal", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_leak", 0, 0, 300, "rr fifo mlfq", 0 },
    { "th_malloc", 0, "MALLOC_CHECK=1", 300, "rr fifo mlfq", 0 },
    { "th_hostile", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_nothread", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_mainexit", 0, 0, 30, "rr fifo mlfq", 0 },
    { "th_forkstdin", 0, 0, 30, "rr fifo mlfq", 0 },
    { "th_sigleader", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_sigpipe", 0, 0, 30, "rr fifo mlfq", 0 },
    { "th_tracesess", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_vfork", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_fclose", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_forkwrite", 0, 0, 30, "rr fifo mlfq", 0 },
    { "th_vforksig", 0, 0, 60, "rr fifo mlfq", 0 },
    { "th_raise", 0, 0, 30, "rr fifo mlfq", 0 },
    { "th_rejoin", 0, 0, 60, "rr fifo mlfq", 0 },
    { "mt_pthread", 0, 0, 60, "rr fifo mlfq", 0 },
    { "mt_spawn", 0, 0, 60, "rr fifo mlfq", 0 },
    { "ps_threads", 0, 0, 60, "rr mlfq", 2 },
    { "lockwatch_threads", 0, 0, 60, "rr fifo mlfq", 3 },
    { "lockwatch_slow", 0, 0, 90, "rr mlfq", 4 },
    { "narrate_threads", 0, 0, 60, "rr mlfq", 5 },
    { "cc_pthread", 0, 0, 120, "rr", 6 },
};

static int run(char **argv, int timeout_s, char *out, size_t cap);

/* The viewers with threads: run a command, expect every string of `want` in its output. */
static int viewer(char **argv, const char *const *want, char *why, size_t cap) {
    static char out[32768];
    int st = run(argv, 80, out, sizeof out);
    for (int i = 0; want[i]; i++)
        if (!strstr(out, want[i])) { snprintf(why, cap, "missing \"%s\" (status %#x)", want[i], st); return 0; }
    int n = 0;
    while (want[n]) n++;
    snprintf(why, cap, "%d expected phrases seen", n);
    return st == 0;
}

static int has_word(const char *list, const char *w) {
    size_t n = strlen(w);
    for (const char *p = list; *p;) {
        while (*p == ' ') p++;
        const char *s = p;
        while (*p && *p != ' ') p++;
        if ((size_t)(p - s) == n && !memcmp(s, w, n)) return 1;
    }
    return 0;
}

static char envbuf[3][64];
static char *envp[4];

/* Run argv with output to a pipe if out != NULL (up to cap bytes kept). Returns the wait
 * status, or -1 on a time-out (the child is killed). */
static int run(char **argv, int timeout_s, char *out, size_t cap) {
    int pfd[2] = { -1, -1 };
    if (out) pipe(pfd);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (out) { dup2(pfd[1], 1); dup2(pfd[1], 2); close(pfd[0]); close(pfd[1]); }
        execve(argv[0], argv, envp);
        printf("th_run: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    size_t used = 0;
    if (out) {
        close(pfd[1]);
        fcntl(pfd[0], F_SETFL, O_NONBLOCK);
        out[0] = 0;
    }
    long t0 = now_ms();
    int st = 0;
    for (;;) {
        if (out) {
            char buf[512];
            ssize_t n;
            while ((n = read(pfd[0], buf, sizeof buf)) > 0) {
                fwrite(buf, 1, (size_t)n, stdout);
                if (used + (size_t)n < cap) { memcpy(out + used, buf, (size_t)n); used += (size_t)n; out[used] = 0; }
            }
        }
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) break;
        if (now_ms() - t0 > timeout_s * 1000L) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            st = -1;
            break;
        }
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, 0);
    }
    if (out) {
        char buf[512];
        ssize_t n;
        while ((n = read(pfd[0], buf, sizeof buf)) > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
            if (used + (size_t)n < cap) { memcpy(out + used, buf, (size_t)n); used += (size_t)n; out[used] = 0; }
        }
        close(pfd[0]);
    }
    while (waitpid(-1, 0, WNOHANG) > 0) ;  /* orphans adopted by init */
    return st;
}

/* ps -L lists every thread of a process with 3 extra threads; plain ps lists it once. */
static int ps_threads(char *why, size_t cap) {
    int pfd[2];
    pipe(pfd);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[1], 1);
        char *av[] = { "/ttest/th_hold", "3", 0 };
        execve(av[0], av, envp);
        _exit(127);
    }
    close(pfd[1]);
    char line[64] = "";
    read(pfd[0], line, sizeof line - 1);
    close(pfd[0]);
    static char out[8192];
    char *psl[] = { "/bin/ps", "-L", 0 }, *ps[] = { "/bin/ps", 0 };
    run(psl, 20, out, sizeof out);
    int lines = 0, plines = 0;
    char pidstr[16];
    snprintf(pidstr, sizeof pidstr, "%d", pid);
    for (char *p = out; (p = strstr(p, "th_hold")); p++) lines++;
    static char out2[8192];
    run(ps, 20, out2, sizeof out2);
    for (char *p = out2; (p = strstr(p, "th_hold")); p++) plines++;
    kill(pid, SIGKILL);
    waitpid(pid, 0, 0);
    snprintf(why, cap, "ps -L shows th_hold %d times (4 expected), ps %d times (1 expected)", lines, plines);
    return lines == 4 && plines == 1;
}

int main(int argc, char **argv) {
    static char words_buf[512];
    char *words[32];
    int nwords = 0;
    size_t used = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '/') continue;     /* the "#!" script's own path */
        size_t n = strlen(argv[i]);
        if (used + n + 2 > sizeof words_buf) break;
        memcpy(words_buf + used, argv[i], n);
        used += n;
        words_buf[used++] = ' ';
    }
    for (char *p = words_buf; *p && nwords < 32;) {
        while (*p == ' ') *p++ = 0;
        if (!*p) break;
        words[nwords++] = p;
        while (*p && *p != ' ') p++;
    }
    const char *policy = nwords ? words[0] : "rr";
    snprintf(envbuf[0], sizeof envbuf[0], "THTEST_SCHED=%s", policy);
    snprintf(envbuf[1], sizeof envbuf[1], "PATH=/bin:/sbin:/usr/bin");
    struct sysinfo si;
    sysinfo(&si);
    unsigned long free0 = si.freeram;
    printf("THRTEST start policy=%s freeram=%lu\n", policy, free0);
    int pass = 0, fail = 0;
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        const struct test *t = &tests[i];
        if (nwords > 1) {
            int want = 0;
            for (int k = 1; k < nwords; k++) if (!strcmp(words[k], t->name)) want = 1;
            if (!want) continue;
        } else if (!has_word(t->policies, policy)) {
            continue;
        }
        envp[0] = envbuf[0];
        envp[1] = envbuf[1];
        envp[2] = t->env ? (char *)t->env : 0;
        envp[3] = 0;
        char path[64], why[200] = "";
        snprintf(path, sizeof path, "/ttest/%s", t->name);
        long t0 = now_ms();
        int ok;
        printf("THRTEST RUN %s\n", t->name);
        if (t->kind == 1) {
            static char out[4096], cmd[128];
            snprintf(cmd, sizeof cmd, "%s; echo status=$?", path);
            char *av[] = { "/bin/sh", "-c", cmd, 0 };
            int st = run(av, t->timeout_s, out, sizeof out);
            ok = st == 0 && strstr(out, "status=139") != 0;
            snprintf(why, sizeof why, "shell status line: %s", strstr(out, "status=") ? strstr(out, "status=") : "missing");
        } else if (t->kind == 2) {
            ok = ps_threads(why, sizeof why);
        } else if (t->kind == 3) {
            /* lockwatch names the demo's mutexes and shows the deadlock and its time-out */
            char *av[] = { "/bin/lockwatch", "-K", "/usr/demo/thread-deadlock", 0 };
            static const char *const want[] = { "must WAIT for mutex lock_b: another thread holds it",
                "must WAIT for mutex lock_a: another thread holds it", "the time-out expired",
                "releases mutex lock_a and wakes", "waits for thread", "DEADLOCK",
                "lock_b", 0 };
            ok = viewer(av, want, why, sizeof why);
        } else if (t->kind == 4) {
            /* slow motion with threads: every futex event holds the system 30 ms */
            char *av[] = { "/bin/lockwatch", "-K", "-s", "30", "/usr/demo/thread-prodcons", "-n", "6", "-w", "2", 0 };
            static const char *const want[] = { "sleeps on condition variable fill", "signals condition variable",
                "wakes up from condition variable", "6 of 6 items consumed", 0 };
            ok = viewer(av, want, why, sizeof why);
        } else if (t->kind == 5) {
            char *av[] = { "/bin/narrate", "-K", "-k", "thread,futex", "/usr/demo/thread-sem", 0 };
            static const char *const want[] = { "creates a new THREAD", "ends;", 0 };
            ok = viewer(av, want, why, sizeof why);
        } else if (t->kind == 6) {
            /* kern36's own compiler builds a pthread program inside kern36 */
            char *av[] = { "/bin/sh", "-c", "cc -o /tmp/tr /usr/demo/src/thread-race.c && /tmp/tr -l -n 20000", 0 };
            static const char *const want[] = { "with a mutex", "no update lost", 0 };
            ok = viewer(av, want, why, sizeof why);
        } else {
            char *av[] = { path, (char *)t->arg, 0 };
            int st = run(av, t->timeout_s, 0, 0);
            ok = st == 0;
            if (st == -1) snprintf(why, sizeof why, "timeout");
            else if (WIFSIGNALED(st)) snprintf(why, sizeof why, "killed by signal %d", WTERMSIG(st));
            else if (st) snprintf(why, sizeof why, "exit %d", WEXITSTATUS(st));
        }
        long ms = now_ms() - t0;
        if (ok) { printf("THRTEST PASS %s (%ld ms)%s%s\n", t->name, ms, why[0] ? " " : "", why); pass++; }
        else { printf("THRTEST FAIL %s (%s)\n", t->name, why); fail++; }
        fflush(stdout);
    }
    struct timespec ts = { 0, 200 * 1000000L };
    nanosleep(&ts, 0);
    while (waitpid(-1, 0, WNOHANG) > 0) ;
    sysinfo(&si);
    printf("THRTEST SUMMARY policy=%s pass=%d fail=%d freeram=%lu (start %lu) procs=%u\n", policy, pass, fail,
           si.freeram, free0, si.procs);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
