/* watch - the session, read loop and pacing keys shared by the kern36 viewers (watch.h).
 *
 * Pacing lives in the kernel (k36_trace_ctl ops 7-15, docs/tracing.md section 12): the
 * viewer only chooses a mode. This file maps the keys onto those modes:
 *   running    K36TR_PACE_RUN (full speed) or K36TR_PACE_SLOW (+/- change the delay)
 *   stepping   K36TR_PACE_STEP: the kernel holds after every paced event; s continues
 * SPACE switches between the two (pausing at once with K36TR_PAUSE).
 * One key, one event: after the paced event that caused a hold, the process on the CPU may
 * still record a few events on its way to the safe point where it stops (the READY of the
 * child it just forked, ...). In step mode the viewer keeps events in a queue and shows
 * them up to and including ONE paced event per key; only when the queue holds no paced
 * event any more does the key release the kernel (K36TR_CONTINUE). The viewer itself is
 * never held: the kernel schedules the session's owner outside the policy and keeps the
 * keyboard interrupt and the console working, so the keys always answer. While waiting
 * for a key the loop calls k36_trace_read at least every 200 ms, which tells the kernel's
 * watchdog that the viewer is alive (a viewer that stops answering is released after
 * 10 s). */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <k36.h>
#include "watch.h"

static FILE *logf;
static int self_pid, cmd_pid, stop_flag;
static volatile sig_atomic_t interrupted;
static uint64_t base_ns, held_total_ns, hold_start_ns;
static int in_hold;

/* ---- names ------------------------------------------------------------------------------- */

#define NCACHE 512
static struct { int pid; char comm[K36TR_COMM_LEN + 1]; } cache[NCACHE];

static void remember(int pid, const char *comm) {
    if (pid <= 0 || !comm || !comm[0]) return;
    int i = pid % NCACHE;
    cache[i].pid = pid;
    memcpy(cache[i].comm, comm, K36TR_COMM_LEN);
    cache[i].comm[K36TR_COMM_LEN] = 0;
}

const char *watch_comm(int pid) {
    if (pid == 0) return "idle";
    int i = pid % NCACHE;
    if (cache[i].pid == pid) return cache[i].comm;
    struct k36_procinfo pi;
    for (int k = 0; k36_procinfo(k, &pi) == 0; k++) {
        if (pi.pid != pid) continue;
        remember(pid, pi.name);
        return cache[i].comm;
    }
    return "";
}

static void learn(const struct k36_trace_event *e) {
    if (e->kind == K36TR_EV_PACE_HOLD || e->kind == K36TR_EV_PACE_RELEASE) return;
    remember(e->pid, e->comm);
    switch (e->kind) {
    case K36TR_EV_CTXSW: remember(e->u.sw.to_pid, e->u.sw.to_comm); break;
    case K36TR_EV_PROC_FORK: remember(e->u.fork.child_pid, e->comm); break;
    case K36TR_EV_PROC_REAP: remember(e->u.reap.child_pid, e->u.reap.child_comm); break;
    }
}

/* ---- output -------------------------------------------------------------------------------- */

void watch_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (logf) {
        va_start(ap, fmt);
        vfprintf(logf, fmt, ap);
        va_end(ap);
    }
}

void watch_flush(void) {
    fflush(stdout);
    if (logf) fflush(logf);
}

uint64_t watch_time_ns(const struct k36_trace_event *e) {
    uint64_t t = in_hold && e->ts_ns > hold_start_ns ? hold_start_ns : e->ts_ns;
    t = t > held_total_ns ? t - held_total_ns : 0;
    return t > base_ns ? t - base_ns : 0;
}

int watch_self(void) { return self_pid; }
void watch_stop(void) { stop_flag = 1; }
int watch_cmd_pid(void) { return cmd_pid; }

/* ---- options ------------------------------------------------------------------------------- */

static const char *prog = "watch";

void watch_init(struct watch_opts *o, const char *name, uint32_t mask) {
    memset(o, 0, sizeof *o);
    o->prog = prog = name;
    o->mask = mask;
    o->follow = 1;
    o->keys = -1;
}

void watch_usage(void) {
    fprintf(stderr,
            "  CMD [ARG...]  run CMD and watch it and its children\n"
            "  -p PID        watch a running process     -a  the whole system (root)\n"
            "  -s MS         slow motion: hold MS ms after each event\n"
            "  -S            step mode: hold after each event until a key\n"
            "  -o FILE       also write the output to FILE   -d SEC  stop after SEC seconds\n"
            "  -K            ignore the keyboard          -v  more detail\n"
            "  keys: SPACE pause/resume, s or ENTER one step, + faster, - slower, q quit\n");
}

int watch_getopt(struct watch_opts *o, int argc, char **argv, const char *own,
                 int (*own_fn)(int c, const char *optarg, void *arg), void *arg) {
    char spec[96];
    snprintf(spec, sizeof spec, "+p:as:So:d:vKh%s", own ? own : "");
    int c;
    while ((c = getopt(argc, argv, spec)) != -1) {
        switch (c) {
        case 'p': o->pid = atoi(optarg); if (o->pid <= 0) return -1; break;
        case 'a': o->system = 1; break;
        case 's': o->slow_ms = atoi(optarg); if (o->slow_ms < 1 || o->slow_ms > 10000) return -1; break;
        case 'S': o->step = 1; break;
        case 'o': o->log_path = optarg; break;
        case 'd': o->seconds = atoi(optarg); if (o->seconds <= 0) return -1; break;
        case 'v': o->verbose++; break;
        case 'K': o->keys = 0; break;
        case 'h': return -1;
        default:
            if (c != '?' && own_fn && strchr(own ? own : "", c)) {
                if (own_fn(c, optarg, arg) < 0) return -1;
                break;
            }
            return -1;
        }
    }
    if (optind < argc) o->cmd = argv + optind;
    if ((o->pid != 0) + (o->system != 0) + (o->cmd != NULL) > 1 &&
        !(o->system_cmd_ok && o->system && o->cmd && !o->pid)) {
        fprintf(stderr, "%s: give only one of CMD, -p PID and -a\n", prog);
        return -1;
    }
    if (!o->pid && !o->system && !o->cmd) {
        if (!o->no_cmd_ok) return -1;
        o->system = 1;
    }
    return 0;
}

/* ---- pacing and keys ------------------------------------------------------------------------- */

static int delay_ms, stepping, pacing_on;   /* delay_ms: slow motion (0 = full speed) */
/* Events read but not shown yet (step mode). */
#define QCAP 8192
static struct k36_trace_event *queue;
static unsigned qhead, qcount;
static int kernel_held;          /* the kernel holds the system (HOLD seen, no RELEASE yet) */
static int steps_wanted;         /* paced events the user asked to see */
static uint64_t pace_kinds;
static struct termios saved_tio;
static int tio_saved;

static int set_pace(uint32_t mode, int delay) {
    struct k36_trace_pace p = { mode, (uint32_t)delay, pace_kinds, 0, 0 };
    return (int)k36_trace_ctl(K36TR_PACE, &p, 0);
}

static void apply_running(void) {
    set_pace(delay_ms ? K36TR_PACE_SLOW : K36TR_PACE_RUN, delay_ms);
    stepping = 0;
}

static void status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void status(const char *fmt, ...) {
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "[%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "]\n");
}

static void key(int ch) {
    if (!pacing_on) {
        if (ch == 'q' || ch == 'Q') stop_flag = 1;
        return;
    }
    switch (ch) {
    case ' ':
        if (stepping) {
            apply_running();                       /* a mode change releases the hold */
            kernel_held = 0;
            status("running%s; SPACE pauses", delay_ms ? " in slow motion" : "");
        } else {
            set_pace(K36TR_PACE_STEP, 0);
            k36_trace_ctl(K36TR_PAUSE, NULL, 0);
            stepping = 1;
            steps_wanted = 0;
            status("paused: s or ENTER = one step, SPACE = run, q = quit");
        }
        break;
    case 's': case 'S': case '\n': case '\r':
        if (!stepping) {
            set_pace(K36TR_PACE_STEP, 0);
            stepping = 1;
            steps_wanted = 1;
            status("step mode: s or ENTER = one step, SPACE = run, q = quit");
        } else {
            steps_wanted++;                        /* pump() shows it or releases the kernel */
        }
        break;
    case '+': case '=':                            /* faster: half the delay */
        delay_ms = delay_ms > 10 ? delay_ms / 2 : 0;
        if (!stepping) apply_running();
        if (delay_ms) status("faster: %d ms per event", delay_ms);
        else status("full speed");
        break;
    case '-': case '_':                            /* slower: twice the delay */
        delay_ms = delay_ms ? (delay_ms * 2 > 10000 ? 10000 : delay_ms * 2) : 10;
        if (!stepping) apply_running();
        status("slower: %d ms per event", delay_ms);
        break;
    case 'q': case 'Q':
        stop_flag = 1;
        break;
    }
}

static void tty_restore(void) {
    if (tio_saved) tcsetattr(0, TCSANOW, &saved_tio);
    tio_saved = 0;
}

static void tty_keys_mode(void) {
    struct termios t;
    if (tcgetattr(0, &t) < 0) return;
    saved_tio = t;
    tio_saved = 1;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);    /* keys one at a time, not echoed; ISIG stays */
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &t);
}

/* Read the keys waiting on stdin, waiting up to timeout_ms for the first. */
static int keys_enabled, keys_pressed;
static void poll_keys(int timeout_ms) {
    if (!keys_enabled) {
        if (timeout_ms > 0) {
            struct timespec ts = { 0, timeout_ms * 1000000L };
            nanosleep(&ts, NULL);
        }
        return;
    }
    struct pollfd pfd = { 0, POLLIN, 0 };
    if (poll(&pfd, 1, timeout_ms) <= 0) return;
    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) { keys_enabled = 0; return; }
    char buf[16];
    ssize_t n = read(0, buf, sizeof buf);
    if (n <= 0) { keys_enabled = 0; return; }         /* EOF: no more keys */
    for (ssize_t i = 0; i < n; i++) key((unsigned char)buf[i]);
    keys_pressed = 1;
}

/* ---- the run ------------------------------------------------------------------------------- */

static void on_signal(int sig) { (void)sig; interrupted++; }

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static uint32_t next_seq;
static struct k36_trace_event evbuf[128];


static int is_paced(const struct k36_trace_event *e) {
    if (e->kind >= 64 || e->kind == K36TR_EV_PACE_HOLD || e->kind == K36TR_EV_PACE_RELEASE) return 0;
    return pace_kinds ? (int)((pace_kinds >> e->kind) & 1) : 1;
}

static void show(struct watch_opts *o, watch_fn fn, void *arg, const struct k36_trace_event *e) {
    if (e->seq != next_seq)
        watch_printf("--- %u events lost (the trace buffer was full) ---\n", e->seq - next_seq);
    next_seq = e->seq + 1;
    learn(e);
    if (e->kind == K36TR_EV_PACE_HOLD) {
        in_hold = 1;
        hold_start_ns = e->ts_ns;
    } else if (e->kind == K36TR_EV_PACE_RELEASE) {
        in_hold = 0;
        held_total_ns = e->u.release.held_total_ns;
        if (e->u.release.why == K36TR_REL_WATCHDOG) status("the kernel's watchdog ended a hold");
    }
    int pace_ev = e->kind == K36TR_EV_PACE_HOLD || e->kind == K36TR_EV_PACE_RELEASE;
    if ((!pace_ev || o->verbose) && fn(e, arg)) stop_flag = 1;
}

/* Show what may be shown: everything when running; in step mode, up to steps_wanted
 * paced events. Then, if the user wants more and none is queued, release the kernel. */
static void pump(struct watch_opts *o, watch_fn fn, void *arg) {
    while (qcount) {
        struct k36_trace_event *e = &queue[qhead];
        if (stepping && pacing_on && is_paced(e)) {
            if (steps_wanted <= 0) break;
            steps_wanted--;
        }
        show(o, fn, arg, e);
        qhead = (qhead + 1) % QCAP;
        qcount--;
    }
    if (stepping && pacing_on && steps_wanted > 0 && kernel_held) {
        kernel_held = 0;                   /* until the next HOLD arrives */
        k36_trace_ctl(K36TR_CONTINUE, NULL, 1);
    }
    watch_flush();
}

static int deliver(struct watch_opts *o, watch_fn fn, void *arg, long n) {
    for (long i = 0; i < n; i++) {
        const struct k36_trace_event *e = &evbuf[i];
        if (e->kind == K36TR_EV_PACE_HOLD) kernel_held = 1;
        else if (e->kind == K36TR_EV_PACE_RELEASE) kernel_held = 0;
        if (!queue || qcount == QCAP) {    /* no room: show the oldest now */
            if (qcount) { show(o, fn, arg, &queue[qhead]); qhead = (qhead + 1) % QCAP; qcount--; }
            if (!queue) { show(o, fn, arg, e); continue; }
        }
        queue[(qhead + qcount) % QCAP] = *e;
        qcount++;
    }
    pump(o, fn, arg);
    return 0;
}

static long drain(struct watch_opts *o, watch_fn fn, void *arg, long timeout_ms) {
    long n = k36_trace_read(evbuf, 128, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    deliver(o, fn, arg, n);
    return n;
}

int watch_run(struct watch_opts *o, watch_fn fn, void *arg) {
    prog = o->prog;
    self_pid = getpid();
    if (o->log_path && !(logf = fopen(o->log_path, "w"))) {
        fprintf(stderr, "%s: %s: %s\n", prog, o->log_path, strerror(errno));
        return 1;
    }
    int procmode = !o->system && (o->cmd || o->pid);   /* -a CMD: the whole system, until CMD ends */
    struct k36_trace_config cfg = { procmode ? K36TR_MODE_PROC : K36TR_MODE_SYSTEM, o->mask,
                                    procmode && o->follow ? K36TR_FOLLOW : 0, o->pid };
    if (k36_trace_ctl(K36TR_START, &cfg, 0) < 0) {
        if (errno == ENOSYS) fprintf(stderr, "%s: needs kern36's tracing system calls (k36_trace_ctl)\n", prog);
        else if (errno == EBUSY) fprintf(stderr, "%s: another program is tracing (one session at a time)\n", prog);
        else if (errno == EPERM && !o->pid)
            fprintf(stderr, "%s: watching the whole system needs root: try 'sudo %s -a', or '%s CMD' "
                            "for a command of your own\n", prog, prog, prog);
        else if (errno == EPERM) fprintf(stderr, "%s: %d: not your process\n", prog, o->pid);
        else if (errno == ESRCH) fprintf(stderr, "%s: %d: no such process\n", prog, o->pid);
        else fprintf(stderr, "%s: k36_trace_ctl: %s\n", prog, strerror(errno));
        return 1;
    }
    struct timespec ts0;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    base_ns = (uint64_t)ts0.tv_sec * 1000000000ULL + (uint64_t)ts0.tv_nsec;

    /* Pacing: on whenever it can be used (keys, -s, -S), so that the viewer runs outside
     * the scheduling policy and SPACE can pause at any moment. */
    keys_enabled = o->keys < 0 ? isatty(0) : o->keys;
    pace_kinds = o->pace_kinds;
    delay_ms = o->slow_ms;
    if (keys_enabled || o->slow_ms || o->step) {
        pacing_on = 1;
        int r = o->step ? set_pace(K36TR_PACE_STEP, 0)
                        : o->slow_ms ? set_pace(K36TR_PACE_SLOW, o->slow_ms)
                                     : set_pace(K36TR_PACE_RUN, 0);
        if (r < 0) {
            pacing_on = 0;
            if (o->slow_ms || o->step) fprintf(stderr, "%s: this kernel cannot pace events: %s\n", prog,
                                               strerror(errno));
        }
        stepping = o->step;
    }
    if (keys_enabled) tty_keys_mode();
    queue = malloc(QCAP * sizeof *queue);         /* NULL: events are shown at once */
    steps_wanted = 1;                              /* -S: show the first event */
    if (o->step && pacing_on)
        status("step mode: s or ENTER = one step, SPACE = run, q = quit");

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGQUIT, on_signal);
    if (o->cmd) {
        fflush(NULL);
        cmd_pid = fork();
        if (cmd_pid < 0) { perror("fork"); k36_trace_ctl(K36TR_STOP, NULL, 0); tty_restore(); return 1; }
        if (cmd_pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            if (procmode && k36_trace_ctl(K36TR_TRACEME, NULL, 0) < 0) _exit(127);
            execvp(o->cmd[0], o->cmd);
            fprintf(stderr, "%s: %s: %s\n", prog, o->cmd[0], strerror(errno));
            _exit(127);
        }
    }

    int child_status = 0, child_done = 0, handled_int = 0;
    long t_end = o->seconds ? now_ms() + o->seconds * 1000L : 0;
    while (!stop_flag) {
        long n = drain(o, fn, arg, kernel_held || (stepping && qcount) ? 0 : 50);
        if (n < 0) { perror("k36_trace_read"); break; }
        if (interrupted > handled_int) {
            handled_int = (int)interrupted;
            if (pacing_on) { set_pace(K36TR_PACE_OFF, 0); pacing_on = 0; }  /* release at once */
            if (!cmd_pid || child_done || handled_int > 1) break;
        }
        keys_pressed = 0;
        if (n > 0) { poll_keys(0); if (keys_pressed) pump(o, fn, arg); continue; }
        poll_keys(kernel_held || (stepping && qcount) ? 200 : 0);
        if (keys_pressed) { pump(o, fn, arg); continue; }
        if (t_end && now_ms() >= t_end) break;
        if (kernel_held || (stepping && qcount)) continue;   /* waiting for a key */
        struct k36_trace_status st;
        memset(&st, 0, sizeof st);
        k36_trace_ctl(K36TR_STATUS, &st, 0);
        if (cmd_pid && !child_done && waitpid(cmd_pid, &child_status, WNOHANG) == cmd_pid) child_done = 1;
        if (cmd_pid && child_done && (st.ntraced == 0 || !procmode) && st.pending == 0) break;
        if (o->pid && st.ntraced == 0 && st.pending == 0) break;
    }
    if (pacing_on) set_pace(K36TR_PACE_OFF, 0);
    stepping = 0;
    pump(o, fn, arg);                              /* show what is still queued */
    k36_trace_ctl(K36TR_STOP, NULL, 0);
    if (stop_flag && cmd_pid && !child_done) kill(cmd_pid, SIGTERM);   /* q: the command ends too */
    while (drain(o, fn, arg, 0) > 0) ;
    tty_restore();
    struct k36_trace_status st;
    memset(&st, 0, sizeof st);
    k36_trace_ctl(K36TR_STATUS, &st, 0);
    if (!o->quiet)
        fprintf(stderr, "%s: %llu events, %llu lost\n", prog, (unsigned long long)st.recorded,
                (unsigned long long)st.dropped);
    if (logf) { fclose(logf); logf = NULL; }
    if (cmd_pid) {
        if (!child_done) waitpid(cmd_pid, &child_status, 0);
        return WIFEXITED(child_status) ? WEXITSTATUS(child_status) : 128 + WTERMSIG(child_status);
    }
    return 0;
}
