#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Test init: runs every process-core test program as a child, prints one PASS/FAIL line
 * per test, reaps orphans, then powers the machine off. argv[1] = scheduler policy name
 * (passed by the /ptest/init_<policy> "#!" scripts), which selects the test list.
 * Optional argv[2..]: only run these tests. */
#include "tlib.h"

struct test { const char *name; int timeout_s; const char *policies; };
static const struct test tests[] = {
    { "t_hello", 10, "rr fifo mlfq" },
    { "t_exc", 30, "rr" },
    { "t_fork", 30, "rr fifo mlfq" },
    { "t_exec", 30, "rr fifo" },
    { "t_cow", 30, "rr" },
    { "t_mm", 30, "rr" },
    { "t_signal", 30, "rr" },
    { "t_sleep", 30, "rr fifo mlfq" },
    { "t_fpu", 60, "rr mlfq" },
    { "t_preempt", 30, "rr mlfq" },
    { "t_sched", 60, "rr fifo mlfq" },
    { "t_forkleak", 240, "rr" },
    { "t_bomb", 60, "rr" },
    { "t_fuzz", 240, "rr" },
    { "m_hello", 30, "rr" },
    { "m_proc", 30, "rr" },
};

static int has_word(const char *list, const char *w) {
    size_t n = strlen(w);
    for (const char *p = list; *p; ) {
        while (*p == ' ') p++;
        const char *s = p;
        while (*p && *p != ' ') p++;
        if ((size_t)(p - s) == n && !memcmp(s, w, n)) return 1;
    }
    return 0;
}

static void reap_orphans(void) {
    int st;
    while (t_wait4(-1, &st, WNOHANG) > 0) ;
}

/* argv[1..] split at spaces (a "#!" line passes everything after the interpreter as ONE
 * argument): word 0 = policy, further words = the only tests to run. */
static char wbuf[512];
static char *words[32];
static int nwords;

int main(int argc, char **argv, char **envp) {
    size_t used = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '/') continue;         /* the "#!" script's own path */
        size_t n = strlen(argv[i]);
        if (used + n + 2 > sizeof wbuf) break;
        memcpy(wbuf + used, argv[i], n);
        used += n;
        wbuf[used++] = ' ';
    }
    wbuf[used] = 0;
    for (char *p = wbuf; *p && nwords < 32; ) {
        while (*p == ' ') *p++ = 0;
        if (!*p) break;
        words[nwords++] = p;
        while (*p && *p != ' ') p++;
    }
    const char *policy = nwords ? words[0] : "rr";
    if (t_getpid() != 1) tprintf("t_init: warning: not pid 1\n");
    tprintf("PROCTEST start policy=%s\n", policy);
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
        char path[64] = "/ptest/";
        memcpy(path + 7, t->name, strlen(t->name) + 1);
        long t0 = now_ms();
        long pid = t_fork();
        if (pid == 0) {
            char *av[] = { path, (char *)policy, 0 };
            long r = t_execve(path, av, envp);
            tprintf("t_init: exec %s failed: %ld\n", path, r);
            t_exit(127);
        }
        if (pid < 0) { tprintf("PROCTEST FAIL %s (fork: %ld)\n", t->name, pid); fail++; continue; }
        int st = 0, done = 0, timed_out = 0;
        while (!done) {
            long r = t_wait4(-1, &st, WNOHANG);
            if (r == pid) { done = 1; break; }
            if (r > 0) continue;                 /* an orphan adopted by init */
            if (now_ms() - t0 > (long)t->timeout_s * 1000) {
                t_kill(pid, SIGKILL);
                t_wait4(pid, &st, 0);
                timed_out = 1;
                break;
            }
            sleep_ms(20);
        }
        reap_orphans();
        long ms = now_ms() - t0;
        if (!timed_out && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            tprintf("PROCTEST PASS %s (%ld ms)\n", t->name, ms);
            pass++;
        } else {
            if (timed_out) tprintf("PROCTEST FAIL %s (timeout after %ld ms)\n", t->name, ms);
            else if (WIFSIGNALED(st)) tprintf("PROCTEST FAIL %s (killed by signal %d)\n", t->name, WTERMSIG(st));
            else tprintf("PROCTEST FAIL %s (exit %d)\n", t->name, WEXITSTATUS(st));
            fail++;
        }
    }
    sleep_ms(200);
    reap_orphans();
    struct { long uptime; unsigned long loads[3], totalram, freeram, s, b, ts, fs; unsigned short procs; } si;
    sc1(SYS_sysinfo, &si);
    tprintf("PROCTEST SUMMARY policy=%s pass=%d fail=%d procs=%u freeram=%lu\n", policy, pass, fail,
            si.procs, si.freeram);
    sc4(SYS_reboot, 0xfee1dead, 672274793, 0x4321FEDC, 0);
    return 0;
}
#endif
