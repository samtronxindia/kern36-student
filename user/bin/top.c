/* top - a full-screen process monitor that refreshes itself.
 *   top [-b] [-H] [-n COUNT] [-d SECONDS] [-o cpu|mem|pid|time]
 * Every few seconds (-d, default 3) it takes a sample of every process and prints a
 * summary (uptime, load average, process counts, how the CPU's time was split between
 * user code, the kernel and idling, memory) and a table sorted by %CPU: the share of one
 * CPU each process used SINCE THE PREVIOUS SAMPLE (the difference of its CPU time divided
 * by the time between the samples).
 *
 * Where the numbers come from on kern36 (no /proc): k36_procinfo (pid, user, priority,
 * memory, total CPU time, name), k36_kinfo(K36_KINFO_PROCSTAT) (state including D, user and
 * system CPU time), k36_kinfo(K36_KINFO_CPUSTAT) (user/system/idle time of the whole
 * machine), sysinfo (uptime, load average, memory). The kernel measures CPU time by
 * sampling at each 1 ms timer tick (kernel/proc/acct.c). On Linux, where those calls do not
 * exist, top reads the same things from /proc, so it can be compared with Linux's top.
 *
 * Threads: -H (or the key H) shows one line per THREAD instead of per process, as Linux's
 * top -H: the PID column is then the thread's id (the main thread's is the process id),
 * %CPU and TIME+ are the thread's own, memory is its process's (threads share it). From
 * k36_kinfo(K36_KINFO_THREADS) on kern36, /proc/PID/task on Linux.
 *
 * Keys: q quit, space refresh now, k kill a process (asks for the PID and signal),
 * s change the delay, P sort by %CPU, M sort by memory, N sort by PID, T sort by CPU time,
 * H threads on/off, h help. -b (batch) prints COUNT samples (-n, default 1 with -b) as plain text, for
 * scripts and tests; it does not read the keyboard. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>
#include <dirent.h>
#include <err.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <k36.h>
#include <k36_kinfo.h>
#include "util.h"

struct task {
    int pid, prio;
    unsigned uid;
    char state;
    uint64_t cpu_ms, utime_ms, stime_ms, rss_kb, vsz_kb;
    int pcpu10;                 /* %CPU x 10 over the last interval */
    char name[32];
};

struct sample {
    struct task *t;
    int n, cap;
    uint64_t when_ms;           /* monotonic */
    uint64_t user_ms, sys_ms, idle_ms;
    int have_cpu;
};

static int linux_mode;          /* reading /proc instead of the kern36 calls */
static int threads_mode;        /* -H: one line per thread */
static enum { S_CPU, S_MEM, S_PID, S_TIME } sort_by = S_CPU;
static int batch, iterations = -1;
static long delay_ms = 3000;
static int tty = -1, raw;
static struct termios saved;
static int rows = 24, cols = 80;
static char msg[160];

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static struct task *add_task(struct sample *s) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->t = xrealloc(s->t, (size_t)s->cap * sizeof *s->t);
    }
    struct task *t = &s->t[s->n++];
    memset(t, 0, sizeof *t);
    return t;
}

/* Value of "key N" in k36_kinfo "key value" text. */
static uint64_t kv(const char *text, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, key, kl) && p[kl] == ' ') return strtoull(p + kl + 1, NULL, 10);
    return 0;
}

/* ---- kern36 ---- */
/* -H: every thread, with its process's user and memory. */
static void sample_kern36_threads(struct sample *s) {
    static struct k36_procinfo pi[512];
    int np = 0;
    while (np < 512 && k36_procinfo(np, &pi[np]) == 0) np++;
    char *txt = kinfo_text(K36_KINFO_THREADS);
    if (!txt) return;
    char *save, *ln;
    for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        if (ln[0] == '#') continue;
        char *c[8];
        if (split_cols(ln, c, 8) < 8) continue;
        struct task *t = add_task(s);
        int tgid = atoi(c[0]);
        t->pid = atoi(c[1]);
        t->state = c[2][0];
        t->prio = atoi(c[3]);
        t->utime_ms = strtoull(c[4], NULL, 10);
        t->stime_ms = strtoull(c[5], NULL, 10);
        t->cpu_ms = t->utime_ms + t->stime_ms;
        snprintf(t->name, sizeof t->name, "%s", c[7]);
        for (int i = 0; i < np; i++) {
            if (pi[i].pid != tgid) continue;
            t->uid = pi[i].uid;
            t->rss_kb = pi[i].rss_bytes / 1024;
            t->vsz_kb = pi[i].vm_bytes / 1024;
        }
    }
    free(txt);
}

static void sample_kern36(struct sample *s) {
    if (threads_mode) {
        sample_kern36_threads(s);
        goto cpu;
    }
    struct k36_procinfo p;
    for (int i = 0; k36_procinfo(i, &p) == 0; i++) {
        struct task *t = add_task(s);
        t->pid = p.pid;
        t->uid = p.uid;
        t->state = (char)p.state;
        t->prio = p.priority;
        t->cpu_ms = p.cpu_ms;
        t->rss_kb = p.rss_bytes / 1024;
        t->vsz_kb = p.vm_bytes / 1024;
        snprintf(t->name, sizeof t->name, "%s", p.name);
    }
    char *ps = kinfo_text(K36_KINFO_PROCSTAT);     /* older kernels: -EINVAL, columns stay 0 */
    if (ps) {
        char *save, *ln;
        for (ln = strtok_r(ps, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            if (ln[0] == '#') continue;
            char *c[10];
            if (split_cols(ln, c, 10) < 10) continue;
            int pid = atoi(c[0]);
            for (int i = 0; i < s->n; i++) {
                if (s->t[i].pid != pid) continue;
                s->t[i].state = c[1][0];
                s->t[i].utime_ms = strtoull(c[2], NULL, 10);
                s->t[i].stime_ms = strtoull(c[3], NULL, 10);
            }
        }
        free(ps);
    }
cpu:;
    char *cs = kinfo_text(K36_KINFO_CPUSTAT);
    if (cs) {
        s->user_ms = kv(cs, "user_ms");
        s->sys_ms = kv(cs, "system_ms");
        s->idle_ms = kv(cs, "idle_ms");
        s->have_cpu = 1;
        free(cs);
    }
}

/* ---- Linux (/proc), for comparison on the build host ---- */
static char *slurp(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return NULL;
    buf[n] = 0;
    return buf;
}

/* One /proc/.../stat file (a process, or with -H a thread of process `pid`). */
static void linux_stat(struct sample *s, const char *path, const char *pid, char *buf, size_t cap, long hz,
                       long page_kb) {
    if (!slurp(path, buf, cap)) return;
    char *lp = strchr(buf, '('), *rp = strrchr(buf, ')');
    if (!lp || !rp) return;
    struct task *t = add_task(s);
    t->pid = atoi(buf);
    snprintf(t->name, sizeof t->name, "%.*s", (int)(rp - lp - 1 < 31 ? rp - lp - 1 : 31), lp + 1);
    char *f = rp + 2;
    t->state = *f;
    /* fields after the state: 4 ppid ... 14 utime 15 stime ... 18 priority ... 23 vsize 24 rss */
    char *fld[25] = { 0 };
    int k = 3;
    for (char *q = f; *q && k < 25;) {
        while (*q == ' ') q++;
        fld[k++] = q;
        while (*q && *q != ' ') q++;
    }
    if (k < 25) { s->n--; return; }
    t->utime_ms = strtoull(fld[14], NULL, 10) * 1000 / (unsigned long long)hz;
    t->stime_ms = strtoull(fld[15], NULL, 10) * 1000 / (unsigned long long)hz;
    t->cpu_ms = t->utime_ms + t->stime_ms;
    t->prio = atoi(fld[18]);
    t->vsz_kb = strtoull(fld[23], NULL, 10) / 1024;
    t->rss_kb = strtoull(fld[24], NULL, 10) * (unsigned long long)page_kb;
    struct stat st;
    char dir[64];
    snprintf(dir, sizeof dir, "/proc/%s", pid);
    if (stat(dir, &st) == 0) t->uid = st.st_uid;
}

static void sample_linux(struct sample *s) {
    long hz = 100;              /* USER_HZ: the unit of /proc times on every Linux */
    long page_kb = 4;
    char buf[4096];
    if (slurp("/proc/stat", buf, sizeof buf) && !strncmp(buf, "cpu ", 4)) {
        unsigned long long v[8] = { 0 };
        char *p = buf + 4;
        for (int i = 0; i < 8; i++) v[i] = strtoull(p, &p, 10);
        s->user_ms = (v[0] + v[1]) * 1000 / (unsigned long long)hz;
        s->sys_ms = (v[2] + v[5] + v[6]) * 1000 / (unsigned long long)hz;
        s->idle_ms = (v[3] + v[4]) * 1000 / (unsigned long long)hz;
        s->have_cpu = 1;
    }
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[300];
        if (!threads_mode) {
            snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
            linux_stat(s, path, e->d_name, buf, sizeof buf, hz, page_kb);
            continue;
        }
        snprintf(path, sizeof path, "/proc/%s/task", e->d_name);       /* -H: each thread */
        DIR *td = opendir(path);
        if (!td) continue;
        struct dirent *te;
        while ((te = readdir(td))) {
            if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
            snprintf(path, sizeof path, "/proc/%s/task/%s/stat", e->d_name, te->d_name);
            linux_stat(s, path, e->d_name, buf, sizeof buf, hz, page_kb);
        }
        closedir(td);
    }
    closedir(d);
}

static void take(struct sample *s) {
    s->n = 0;
    s->have_cpu = 0;
    s->when_ms = mono_ms();
    if (linux_mode) sample_linux(s);
    else sample_kern36(s);
}

/* %CPU of each task in cur from the difference to prev. */
static void rate(struct sample *cur, const struct sample *prev) {
    uint64_t dt = cur->when_ms > prev->when_ms ? cur->when_ms - prev->when_ms : 1;
    for (int i = 0; i < cur->n; i++) {
        struct task *t = &cur->t[i];
        uint64_t before = 0;
        int found = 0;
        for (int k = 0; k < prev->n; k++)
            if (prev->t[k].pid == t->pid) { before = prev->t[k].cpu_ms; found = 1; break; }
        uint64_t used = t->cpu_ms >= before ? t->cpu_ms - before : 0;
        if (!found) used = t->cpu_ms;       /* started during the interval */
        uint64_t p = used * 1000 / dt;
        t->pcpu10 = p > 9999 ? 9999 : (int)p;
    }
}

static int cmp_task(const void *a, const void *b) {
    const struct task *x = a, *y = b;
    long long d = 0;
    switch (sort_by) {
    case S_CPU: d = (long long)y->pcpu10 - x->pcpu10; if (!d) d = (long long)y->cpu_ms - (long long)x->cpu_ms; break;
    case S_MEM: d = (long long)y->rss_kb - (long long)x->rss_kb; break;
    case S_TIME: d = (long long)y->cpu_ms - (long long)x->cpu_ms; break;
    case S_PID: break;
    }
    if (!d) d = x->pid - y->pid;
    return d < 0 ? -1 : d > 0;
}

/* ---- output ---- */
static char *ob;
static size_t obn, obcap;
static int out_rows;            /* lines written in this frame */
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof line) n = sizeof line - 1;
    if (!batch) {                                /* cut at the screen width */
        if (out_rows >= rows - 1) return;   /* the last row stays empty: a newline there would scroll */
        int nl = n > 0 && line[n - 1] == '\n';
        if (n - nl > cols) { n = cols; line[n] = 0; if (nl) line[n++] = '\n'; }
        if (nl) { line[n - 1] = 0; n--; }
        if (obn + (size_t)n + 16 > obcap) { obcap = (obn + (size_t)n + 16) * 2; ob = xrealloc(ob, obcap); }
        memcpy(ob + obn, line, (size_t)n);
        obn += (size_t)n;
        if (nl) {
            memcpy(ob + obn, "\x1b[K\r\n", 5);
            obn += 5;
            out_rows++;
        }
        return;
    }
    fwrite(line, 1, (size_t)n, stdout);
}

static void pct(char *b, size_t cap, uint64_t part, uint64_t whole) {
    uint64_t v = whole ? (part * 1000 + whole / 2) / whole : 0;
    snprintf(b, cap, "%3llu.%llu", (unsigned long long)(v / 10), (unsigned long long)(v % 10));
}

static void frame(struct sample *cur, const struct sample *prev) {
    struct sysinfo si;
    memset(&si, 0, sizeof si);
    sysinfo(&si);
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    long up = si.uptime;
    char ups[48];
    if (up >= 86400) snprintf(ups, sizeof ups, "%ld day%s, %2ld:%02ld", up / 86400, up / 86400 == 1 ? "" : "s", up / 3600 % 24, up / 60 % 60);
    else snprintf(ups, sizeof ups, "%2ld:%02ld", up / 3600, up / 60 % 60);
    out("top - %02d:%02d:%02d up %s,  load average: %lu.%02lu, %lu.%02lu, %lu.%02lu\n", tm.tm_hour, tm.tm_min,
        tm.tm_sec, ups, si.loads[0] >> 16, (si.loads[0] & 0xffff) * 100 >> 16, si.loads[1] >> 16,
        (si.loads[1] & 0xffff) * 100 >> 16, si.loads[2] >> 16, (si.loads[2] & 0xffff) * 100 >> 16);
    int run = 0, slp = 0, zom = 0, dsk = 0;
    for (int i = 0; i < cur->n; i++) {
        char st = cur->t[i].state;
        if (st == 'R') run++;
        else if (st == 'Z') zom++;
        else if (st == 'D') dsk++;
        else slp++;
    }
    out("%s: %3d total, %3d running, %3d sleeping, %3d uninterruptible, %3d zombie\n",
        threads_mode ? "Threads" : "Tasks", cur->n, run, slp, dsk, zom);
    if (cur->have_cpu && prev->have_cpu) {
        uint64_t u = cur->user_ms - prev->user_ms, s = cur->sys_ms - prev->sys_ms, id = cur->idle_ms - prev->idle_ms;
        uint64_t tot = u + s + id;
        char a[16], b[16], c[16];
        pct(a, sizeof a, u, tot);
        pct(b, sizeof b, s, tot);
        pct(c, sizeof c, id, tot);
        out("%%Cpu(s): %s us, %s sy, %s id\n", a, b, c);
    } else {
        out("%%Cpu(s): (this kernel does not report user/system/idle time)\n");
    }
    unsigned long long mu = si.mem_unit ? si.mem_unit : 1;
    unsigned long long total = si.totalram * mu / 1024, freek = si.freeram * mu / 1024;
    out("KiB Mem: %10llu total, %10llu free, %10llu used\n", total, freek, total - freek);
    if (msg[0] && !batch) { out("%s\n", msg); msg[0] = 0; }
    else out("\n");
    out("%s  PID USER       PR S  %%CPU  %%MEM    VIRT     RES     TIME+ COMMAND%s\n", batch ? "" : "\x1b[7m",
        batch ? "" : "\x1b[0m");
    qsort(cur->t, (size_t)cur->n, sizeof *cur->t, cmp_task);
    for (int i = 0; i < cur->n; i++) {
        struct task *t = &cur->t[i];
        char mem[16];
        pct(mem, sizeof mem, t->rss_kb, total);
        unsigned long long cs = t->cpu_ms / 10;      /* hundredths of a second */
        char tm2[24];
        snprintf(tm2, sizeof tm2, "%llu:%02llu.%02llu", cs / 6000, cs / 100 % 60, cs % 100);
        out("%5d %-9.9s %3d %c %3d.%d %5s %7llu %7llu %9s %s\n", t->pid, user_name(t->uid), t->prio, t->state,
            t->pcpu10 / 10, t->pcpu10 % 10, mem, (unsigned long long)t->vsz_kb, (unsigned long long)t->rss_kb,
            tm2, t->name);
    }
}

/* ---- terminal ---- */
static void restore(void) {
    if (!raw) return;
    char b[32];
    int n = snprintf(b, sizeof b, "\x1b[0m\x1b[?25h\x1b[%d;1H\r\n", out_rows < rows ? out_rows + 1 : rows);
    write_all(1, b, (size_t)n);
    tcsetattr(tty, TCSADRAIN, &saved);
    raw = 0;
}
static void on_signal(int sig) { restore(); signal(sig, SIG_DFL); raise(sig); }

static int key_wait(long ms) {   /* a key, or -1 after ms milliseconds */
    struct pollfd p = { tty, POLLIN, 0 };
    uint64_t end = mono_ms() + (uint64_t)ms;
    for (;;) {
        uint64_t now = mono_ms();
        int left = now >= end ? 0 : (int)(end - now);
        int r = poll(&p, 1, left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        unsigned char c;
        ssize_t n = read(tty, &c, 1);
        if (n == 1) return c;
        if (n == 0) return 'q';
    }
}

static int ask(const char *q, char *ans, size_t cap) {   /* a line on the message row */
    size_t n = 0;
    for (;;) {
        char b[256];
        int k = snprintf(b, sizeof b, "\x1b[5;1H\x1b[K%s%.*s", q, (int)n, ans);
        write_all(1, b, (size_t)k);
        int c = key_wait(60000);
        if (c < 0 || c == 0x1b || c == 3) return 0;
        if (c == '\r' || c == '\n') { ans[n] = 0; return 1; }
        if ((c == 127 || c == 8) && n) { n--; continue; }
        if (c >= 32 && c < 127 && n + 1 < cap) ans[n++] = (char)c;
    }
}

/* "1.5" -> 1500 (no floating point needed). */
static long parse_secs(const char *s) {
    long whole = 0, frac = 0, scale = 1000;
    const char *p = s;
    if (!*p) return -1;
    while (*p >= '0' && *p <= '9') whole = whole * 10 + (*p++ - '0');
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') { if (scale > 1) { scale /= 10; frac += (*p - '0') * scale; } p++; }
    }
    if (*p || whole > 86400) return -1;
    return whole * 1000 + frac;
}

static const char *help_lines[] = {
    "top - keys",
    "",
    "  q          quit                     space   refresh now",
    "  k          kill a process           s       change the delay between updates",
    "  P          sort by %CPU (default)   M       sort by memory (RES)",
    "  N          sort by PID              T       sort by total CPU time",
    "  H          threads: one line per thread on/off (PID is then the thread id)",
    "  h          this help",
    "",
    "%CPU: share of one CPU over the last interval.  RES: resident memory (KiB).",
    "VIRT: size of the address space (KiB).  TIME+: CPU time used, min:sec.hundredths.",
    "S: R runnable, S sleeping, D uninterruptible sleep, I idle kernel thread, Z zombie.",
    "",
    "Press any key to continue.",
};

static void usage(FILE *f) {
    fprintf(f, "usage: top [-b] [-H] [-n COUNT] [-d SECONDS] [-o cpu|mem|pid|time]\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--help")) { usage(stdout); return 0; }
    int c;
    while ((c = getopt(argc, argv, "bHn:d:o:h")) != -1) {
        switch (c) {
        case 'b': batch = 1; break;
        case 'H': threads_mode = 1; break;
        case 'n': iterations = atoi(optarg); if (iterations < 1) errx(2, "-n: need a positive count"); break;
        case 'd': delay_ms = parse_secs(optarg); if (delay_ms < 0) errx(2, "-d: bad delay '%s'", optarg); break;
        case 'o':
            if (!strcmp(optarg, "cpu")) sort_by = S_CPU;
            else if (!strcmp(optarg, "mem")) sort_by = S_MEM;
            else if (!strcmp(optarg, "pid")) sort_by = S_PID;
            else if (!strcmp(optarg, "time")) sort_by = S_TIME;
            else errx(2, "-o: sort by cpu, mem, pid or time");
            break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (delay_ms < 100) delay_ms = 100;
    struct k36_procinfo probe;
    if (k36_procinfo(0, &probe) < 0 && errno == ENOSYS) {
        if (access("/proc/stat", R_OK) != 0) errx(1, "this kernel has neither k36_procinfo nor /proc");
        linux_mode = 1;
    }
    if (!batch && !isatty(1)) batch = 1;              /* output to a pipe or file */
    if (batch && iterations < 0) iterations = 1;
    if (!batch) {
        tty = isatty(0) ? 0 : open("/dev/tty", O_RDONLY | O_CLOEXEC);
        if (tty < 0 || tcgetattr(tty, &saved) < 0) errx(1, "needs a terminal (use -b for batch mode)");
        struct termios t = saved;
        cfmakeraw(&t);
        t.c_oflag |= OPOST;
        if (tcsetattr(tty, TCSADRAIN, &t) == 0) raw = 1;
        signal(SIGTERM, on_signal);
        signal(SIGHUP, on_signal);
        signal(SIGINT, on_signal);
        write_all(1, "\x1b[2J", 4);
    }
    struct sample a = { 0 }, b = { 0 };
    struct sample *prev = &a, *cur = &b;
    take(prev);
    long first = delay_ms < 500 ? delay_ms : 500;   /* a short first interval, then -d */
    if (!batch) {
        int k = key_wait(first);
        if (k == 'q' || k == 3) { restore(); return 0; }
    } else {
        usleep((useconds_t)first * 1000);
    }
    for (int it = 0; iterations < 0 || it < iterations; it++) {
        take(cur);
        rate(cur, prev);
        if (!batch) {
            struct winsize ws;
            if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 5 && ws.ws_col > 20) { rows = ws.ws_row; cols = ws.ws_col; }
            obn = 0;
            out_rows = 0;
            write_all(1, "\x1b[?25l\x1b[H", 9);
        } else if (it) {
            printf("\n");
        }
        frame(cur, prev);
        if (batch) {
            fflush(stdout);
        } else {
            write_all(1, ob, obn);
            write_all(1, "\x1b[J\x1b[?25h", 9);
        }
        struct sample *t = prev;
        prev = cur;
        cur = t;
        if (iterations >= 0 && it + 1 >= iterations) break;
        if (batch) { usleep((useconds_t)delay_ms * 1000); continue; }
        int k = key_wait(delay_ms);
        if (k < 0 || k == ' ') continue;
        char ans[64];
        switch (k) {
        case 'q': case 3: restore(); return 0;
        case 'P': sort_by = S_CPU; break;
        case 'M': sort_by = S_MEM; break;
        case 'N': sort_by = S_PID; break;
        case 'T': sort_by = S_TIME; break;
        case 'H': threads_mode = !threads_mode; take(prev); break;
        case 's': case 'd': {
            char q[64];
            snprintf(q, sizeof q, "Delay between updates in seconds [%ld.%ld]: ", delay_ms / 1000, delay_ms % 1000 / 100);
            if (ask(q, ans, sizeof ans) && ans[0]) {
                long d = parse_secs(ans);
                if (d < 0) snprintf(msg, sizeof msg, "not a number of seconds: %s", ans);
                else delay_ms = d < 100 ? 100 : d;
            }
            break;
        }
        case 'k': {
            if (!ask("PID to kill: ", ans, sizeof ans) || !ans[0]) break;
            int pid = atoi(ans);
            if (pid <= 0) { snprintf(msg, sizeof msg, "not a PID: %s", ans); break; }
            int sig = 15;
            char q[64];
            snprintf(q, sizeof q, "Send pid %d signal [15]: ", pid);
            if (!ask(q, ans, sizeof ans)) break;
            if (ans[0]) sig = atoi(ans);
            if (kill(pid, sig) < 0) snprintf(msg, sizeof msg, "kill %d: %s", pid, strerror(errno));
            else snprintf(msg, sizeof msg, "sent signal %d to pid %d", sig, pid);
            break;
        }
        case 'h': case '?': {
            write_all(1, "\x1b[H\x1b[2J", 7);
            for (size_t i = 0; i < sizeof help_lines / sizeof *help_lines; i++) {
                write_all(1, help_lines[i], strlen(help_lines[i]));
                write_all(1, "\r\n", 2);
            }
            key_wait(600000);
            write_all(1, "\x1b[2J", 4);
            break;
        }
        default:
            snprintf(msg, sizeof msg, "unknown key (h for help, q to quit)");
            break;
        }
    }
    restore();
    return 0;
}
