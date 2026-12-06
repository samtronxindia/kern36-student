/* CPU time accounting: user / system / idle time, per process and for the whole machine,
 * and the load average. Process core (added for top(1) and time(1)).
 *
 * Every timer tick (TIMER_HZ per second) sched_timer_tick() calls proc_account_tick() for
 * the process that was running when the interrupt arrived. That process was either
 *   - the idle process                                   -> an idle tick,
 *   - a kernel thread                                    -> a system tick,
 *   - a user process running its own code (user mode)    -> a user tick,
 *   - a user process inside the kernel (a system call, a page fault, ...) -> a system tick.
 * How do we tell the last two apart without looking at the interrupt frame? When the CPU
 * enters the kernel FROM USER MODE it switches to the top of the process's kernel stack
 * (TSS.RSP0, or syscall_kstack_top for `syscall`) and saves the user registers there, in
 * the frame that proc_uframe(p) points to. Its `vector` field says why we entered: the
 * system-call stub stores SYSCALL_VECTOR (0x100), exceptions store 0..31 and hardware
 * interrupts 32..255. If the timer interrupted user code, the frame at the top of the
 * stack was written by THIS interrupt, so its vector is a hardware-interrupt vector. If
 * the timer interrupted kernel code, its own frame went lower down the same stack, and the
 * top frame still describes how the process entered the kernel (a system call or a fault).
 * (A process switched away inside a hardware-interrupt handler and resumed for the few
 * instructions back to user mode may be charged a user tick for that: rare and harmless.)
 *
 * This is "tick sampling", the same statistical method Linux uses without
 * CONFIG_VIRT_CPU_ACCOUNTING: a process that runs for less than a tick between ticks may be
 * charged nothing, and one that always happens to be running at the tick is charged all of
 * it. Over seconds it is accurate enough for top and time.
 *
 * The load average is Linux's: every 5 seconds count the "active" processes (runnable or
 * in an uninterruptible sleep) and fold the count into three exponentially decaying
 * averages with time constants of 1, 5 and 15 minutes, in 11-bit fixed point. Kernel
 * threads count only while runnable (several of them sleep uninterruptibly for good).
 *
 * Threads: ticks are charged to the THREAD that was running (each struct proc, see
 * thread.c); a process's time is the sum over its threads plus those that have ended
 * (thread_group_times). The load average counts threads, as Linux does. CPUSTAT and
 * PROCSTAT describe processes; K36_KINFO_THREADS lists every thread (ps -L, top -H). */
#include <kernel/io.h>
#include <kernel/kinfo.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/proc_internal.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <stdarg.h>

static uint64_t cpu_ticks_user, cpu_ticks_system, cpu_ticks_idle;

#define FSHIFT   11                  /* bits of fraction */
#define FIXED_1  (1UL << FSHIFT)     /* 1.0 */
#define LOAD_FREQ (5 * TIMER_HZ)     /* recompute every 5 seconds */
#define EXP_1    1884                /* 2048 / exp(5 s / 1 min) */
#define EXP_5    2014                /* 2048 / exp(5 s / 5 min) */
#define EXP_15   2037                /* 2048 / exp(5 s / 15 min) */
static uint64_t avenrun[3];
static unsigned load_countdown = LOAD_FREQ;

static uint64_t calc_load(uint64_t load, uint64_t exp, uint64_t active) {
    return (load * exp + active * (FIXED_1 - exp)) >> FSHIFT;
}

static int is_active(const struct proc *p) {
    if (p == sched_idle()) return 0;
    if (p->state == P_RUNNABLE) return 1;
    return p->state == P_SLEEPING && p->sleep_intr != 1 && !p->kthread;   /* 0, or killable */
}

static void update_load(void) {
    uint64_t active = 0;
    for (int i = 0; i < NPROC; i++)
        if (proc_table[i] && is_active(proc_table[i])) active++;
    active *= FIXED_1;
    avenrun[0] = calc_load(avenrun[0], EXP_1, active);
    avenrun[1] = calc_load(avenrun[1], EXP_5, active);
    avenrun[2] = calc_load(avenrun[2], EXP_15, active);
}

/* Interrupt context (the timer handler): must not sleep. */
void proc_account_tick(struct proc *p) {
    if (--load_countdown == 0) { load_countdown = LOAD_FREQ; update_load(); }
    if (!p) return;
    if (p == sched_idle()) { cpu_ticks_idle++; return; }
    uint64_t v = p->kthread ? SYSCALL_VECTOR : proc_uframe(p)->vector;
    if (v >= 32 && v < 256) { p->uticks++; cpu_ticks_user++; }
    else { p->sticks++; cpu_ticks_system++; }
}

void proc_loadavg(uint64_t out[3]) {
    for (int i = 0; i < 3; i++) out[i] = avenrun[i] << (16 - FSHIFT);   /* sysinfo: 16-bit fraction */
}

/* ---- k36_kinfo text: K36_KINFO_CPUSTAT and K36_KINFO_PROCSTAT (formats in <kernel/kinfo.h>) */

struct atext { char *buf; size_t len, cap; int oom; };

static void aprintf(struct atext *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void aprintf(struct atext *t, const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0 || t->oom) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (t->len + (size_t)n + 1 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        while (nc < t->len + (size_t)n + 1) nc *= 2;
        char *nb = kmalloc(nc);
        if (!nb) { t->oom = 1; return; }
        if (t->buf) { memcpy(nb, t->buf, t->len); kfree(t->buf); }
        t->buf = nb;
        t->cap = nc;
    }
    memcpy(t->buf + t->len, line, (size_t)n);
    t->len += (size_t)n;
    t->buf[t->len] = 0;
}

static uint64_t ms(uint64_t ticks) { return ticks * 1000 / TIMER_HZ; }

/* A process for the listings: a leader that has not been freed. */
static int listed(const struct proc *p) {
    return p && p != sched_idle() && p == p->leader && p->state != P_UNUSED &&
           p->state != P_EMBRYO && p->state != P_DEAD;
}

static void cpustat(struct atext *t) {
    uint64_t f = irq_save();
    uint64_t u = cpu_ticks_user, s = cpu_ticks_system, i = cpu_ticks_idle, la[3];
    for (int k = 0; k < 3; k++) la[k] = avenrun[k];
    irq_restore(f);
    int total = 0, running = 0, sleeping = 0, zombie = 0, kthreads = 0, threads = 0;
    for (int k = 0; k < NPROC; k++) {
        struct proc *p = proc_table[k];
        if (p && p != sched_idle() && thread_alive(p) && !p->kthread) threads++;
        if (!listed(p)) continue;
        int intr;
        char st = thread_group_state(p, &intr);
        total++;
        if (p->kthread) kthreads++;
        if (st == 'R') running++;
        else if (st == 'S') sleeping++;
        else if (st == 'Z') zombie++;
    }
    /* load as hundredths: 2048 = 1.00 */
    aprintf(t, "user_ms %lu\nsystem_ms %lu\nidle_ms %lu\nuptime_ms %lu\nhz %d\n", ms(u), ms(s), ms(i),
            timer_ns() / 1000000, TIMER_HZ);
    aprintf(t, "load_x100 %lu %lu %lu\n", (la[0] * 100 + FIXED_1 / 2) >> FSHIFT,
            (la[1] * 100 + FIXED_1 / 2) >> FSHIFT, (la[2] * 100 + FIXED_1 / 2) >> FSHIFT);
    aprintf(t, "tasks %d\nrunning %d\nsleeping %d\nzombie %d\nkthreads %d\n", total, running, sleeping,
            zombie, kthreads);
    aprintf(t, "threads %d\n", threads);    /* user threads alive, all processes together */
}

static void procstat(struct atext *t) {
    aprintf(t, "# PID STATE UTIME_MS STIME_MS CUTIME_MS CSTIME_MS RSS_KB VSZ_KB KTHREAD NAME\n");
    for (int k = 0; k < NPROC; k++) {
        struct proc *p = proc_table[k];
        if (!listed(p)) continue;
        /* A kernel thread waiting uninterruptibly for work is 'I' (idle), as on Linux:
         * it is not stuck, and it does not count in the load average. */
        int intr;
        char st = thread_group_state(p, &intr);
        if (st == 'S' && !intr) st = p->kthread ? 'I' : 'D';
        uint64_t ticks, u, s;
        thread_group_times(p, &ticks, &u, &s);
        aprintf(t, "%d %c %lu %lu %lu %lu %lu %lu %d %s\n", p->pid, st, ms(u), ms(s), ms(p->cuticks),
                ms(p->csticks), p->as ? (unsigned long)(p->as->rss_pages * PAGE_SIZE / 1024) : 0UL,
                p->as ? (unsigned long)(vm_bytes(p->as) / 1024) : 0UL, p->kthread ? 1 : 0, p->name[0] ? p->name : "-");
    }
}

/* K36_KINFO_THREADS: one line per thread of every user process (kernel threads are not
 * listed: each is its own process in PROCSTAT). */
static void threadstat(struct atext *t) {
    aprintf(t, "# PID TID STATE PRIO UTIME_MS STIME_MS NTHREADS NAME\n");
    for (int k = 0; k < NPROC; k++) {
        struct proc *L = proc_table[k], *p;
        if (!listed(L) || L->kthread) continue;
        for_each_thread(L, p) {
            char st = p->state == P_ZOMBIE ? 'Z' : p->state == P_RUNNABLE ? 'R' : p->sleep_intr == 1 ? 'S' : 'D';
            uint64_t f = irq_save();
            uint64_t u = p->uticks, s = p->sticks;
            irq_restore(f);
            aprintf(t, "%d %d %c %d %lu %lu %d %s\n", L->pid, p->pid, st,
                    p->state == P_ZOMBIE ? 0 : sched_current_policy()->priority(p), ms(u), ms(s),
                    L->nthreads, p->name[0] ? p->name : "-");
        }
    }
}

char *proc_kinfo_text(int what, size_t *len) {
    struct atext t = { 0, 0, 0, 0 };
    if (what == K36_KINFO_CPUSTAT) cpustat(&t);
    else if (what == K36_KINFO_PROCSTAT) procstat(&t);
    else if (what == K36_KINFO_THREADS) threadstat(&t);
    if (t.oom || !t.buf) { kfree(t.buf); *len = 0; return NULL; }
    *len = t.len;
    return t.buf;
}
