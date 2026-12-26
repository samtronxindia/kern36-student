/* init - process 1.
 *
 * What it does, in order:
 *   1. Makes the console its controlling terminal (setsid + TIOCSCTTY) and makes sure
 *      descriptors 0, 1 and 2 are open on it.
 *   2. Sets the host name (sethostname) from the first line of /etc/hostname, if there is one.
 *   3. Reads /etc/inittab (or uses the built-in default below). Each line is
 *          ID:ACTION:COMMAND
 *      ACTION is one of
 *          sysinit   run once at boot, wait for it        (e.g. /bin/sh /etc/rc)
 *          wait      run once after sysinit, wait for it
 *          once      run once, do not wait
 *          respawn   run, and run again whenever it exits  (the login shell)
 *          shutdown  run when the system goes down, wait for it
 *      COMMAND is split at blanks (no quoting); a leading '-' on the program's base name
 *      makes it a login shell (argv[0] = "-sh"). Milestone 4: the console runs /bin/login,
 *      which asks for a user name and password and starts that user's shell:
 *          console:respawn:/bin/login
 *      The ID chooses the terminal (the busybox convention): an ID that names a device in
 *      /dev (tty1 .. tty4, the virtual consoles) runs the command there, with that device
 *      on descriptors 0, 1, 2 and as its controlling terminal; any other ID (console, rc)
 *      runs it on init's own terminal, the console (= tty1). An entry whose device does
 *      not exist is skipped with a message. The default /etc/inittab starts a login on
 *      each of tty1 .. tty4:
 *          tty1:respawn:/bin/login
 *          tty2:respawn:/bin/login   ...
 *      Autologin (tests, demos): "console:respawn:/bin/login -f USER" skips the password
 *      (login accepts -f only from root, and init runs as root).
 *   4. Loops forever: waits for any child (it adopts every orphaned process, so this also
 *      reaps zombies), restarts "respawn" entries, and handles shutdown requests.
 *
 * Shutdown: "halt", "reboot" and "poweroff" (one program, /sbin/reboot) send init a
 * signal: SIGUSR1 = halt, SIGTERM = reboot, SIGUSR2 = power off (the busybox convention);
 * SIGINT (Ctrl+Alt+Del on Linux) also reboots. init then runs the shutdown entries, sends
 * SIGTERM to all processes, waits up to 2 seconds, sends SIGKILL, syncs the disks and calls
 * reboot(2), which unmounts the root filesystem. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <k36.h>

#define MAX_ENTRIES 16
#define MAX_ARGS 16

enum action { A_SYSINIT, A_WAIT, A_ONCE, A_RESPAWN, A_SHUTDOWN };

struct entry {
    char id[16];
    char dev[24];              /* "/dev/tty2" when the ID names a terminal, else "" */
    enum action action;
    char *argv[MAX_ARGS + 1];
    char *line;
    pid_t pid;
    int failures;              /* quick successive exits of a respawn entry */
    struct timespec started;
};

static struct entry entries[MAX_ENTRIES];
static int nentries;
static volatile sig_atomic_t shutdown_request;   /* 0, or RB_* command */

/* The default when /etc/inittab is missing: the boot script, then a login prompt on the
 * console (milestone 4). */
static const char *const default_inittab =
    "rc::sysinit:/bin/sh /etc/rc\n"
    "console::respawn:/bin/login\n";

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof buf) n = sizeof buf - 1;
    if (write(2, "init: ", 6) < 0 || write(2, buf, (size_t)n) < 0) {}
}

static void on_signal(int sig) {
    if (sig == SIGUSR1) shutdown_request = RB_HALT_SYSTEM;
    else if (sig == SIGUSR2) shutdown_request = RB_POWER_OFF;
    else shutdown_request = RB_AUTOBOOT;   /* SIGTERM, SIGINT */
}

static void parse_inittab(char *text) {
    char *save, *line;
    for (line = strtok_r(text, "\n", &save); line && nentries < MAX_ENTRIES; line = strtok_r(0, "\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        /* ID:ACTION:COMMAND  (busybox style "ID::ACTION:COMMAND" is accepted too) */
        char *f1 = line, *c1 = strchr(f1, ':');
        if (!c1) { say("inittab: bad line '%s'\n", line); continue; }
        *c1 = 0;
        char *f2 = c1 + 1;
        if (*f2 == ':') f2++;
        char *c2 = strchr(f2, ':');
        if (!c2) { say("inittab: bad line for '%s'\n", f1); continue; }
        *c2 = 0;
        char *cmd = c2 + 1;
        struct entry *e = &entries[nentries];
        memset(e, 0, sizeof *e);
        snprintf(e->id, sizeof e->id, "%s", f1);
        if (!strcmp(f2, "sysinit")) e->action = A_SYSINIT;
        else if (!strcmp(f2, "wait")) e->action = A_WAIT;
        else if (!strcmp(f2, "once")) e->action = A_ONCE;
        else if (!strcmp(f2, "respawn") || !strcmp(f2, "askfirst")) e->action = A_RESPAWN;
        else if (!strcmp(f2, "shutdown")) e->action = A_SHUTDOWN;
        else { say("inittab: unknown action '%s'\n", f2); continue; }
        e->line = strdup(cmd);
        if (!e->line) continue;
        if (!strncmp(e->id, "tty", 3) && e->id[3]) {
            struct stat st;
            snprintf(e->dev, sizeof e->dev, "/dev/%s", e->id);
            if (stat(e->dev, &st) < 0 || !S_ISCHR(st.st_mode)) {
                say("inittab: no terminal %s; entry '%s' skipped\n", e->dev, e->id);
                free(e->line);
                continue;
            }
        }
        int n = 0;
        char *s2, *w;
        char *copy = strdup(cmd);
        for (w = strtok_r(copy, " \t", &s2); w && n < MAX_ARGS; w = strtok_r(0, " \t", &s2)) e->argv[n++] = w;
        e->argv[n] = 0;
        if (n == 0) { free(copy); free(e->line); continue; }
        nentries++;
    }
}

static void load_inittab(void) {
    static char buf[4096];
    int fd = open("/etc/inittab", O_RDONLY | O_CLOEXEC);
    ssize_t n = -1;
    if (fd >= 0) {
        n = read(fd, buf, sizeof buf - 1);
        close(fd);
    }
    if (n > 0) {
        buf[n] = 0;
        parse_inittab(buf);
    }
    if (nentries == 0) {
        if (fd >= 0) say("/etc/inittab has no usable entries; using the defaults\n");
        snprintf(buf, sizeof buf, "%s", default_inittab);
        parse_inittab(buf);
    }
}

/* Open the console on 0, 1, 2 if they are not open (the kernel normally provides them). */
static void setup_console(void) {
    if (fcntl(0, F_GETFD) < 0) {
        int fd = open("/dev/console", O_RDWR);
        if (fd < 0) fd = open("/dev/tty", O_RDWR);
        if (fd >= 0 && fd != 0) { dup2(fd, 0); close(fd); }
    }
    if (fcntl(1, F_GETFD) < 0) dup2(0, 1);
    if (fcntl(2, F_GETFD) < 0) dup2(0, 2);
}

/* The kernel starts with the node name "kern36"; the first line of /etc/hostname replaces it
 * (what uname -n, gethostname and the shell's \h show). Without the file it stays. */
static void set_hostname(void) {
    char buf[80];
    FILE *f = fopen("/etc/hostname", "r");
    if (!f) return;
    if (fgets(buf, sizeof buf, f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (buf[0] && sethostname(buf, strlen(buf)) < 0) say("cannot set the host name: %s\n", strerror(errno));
    }
    fclose(f);
}

static pid_t start(struct entry *e) {
    pid_t pid = fork();
    if (pid < 0) { say("fork failed for %s: %s\n", e->line, strerror(errno)); return -1; }
    if (pid == 0) {
        /* A new session whose controlling terminal is the console; the child is the
         * foreground process group, so Ctrl+C reaches it (and the shell manages its jobs). */
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, 0);
        for (int s = 1; s < 32; s++) signal(s, SIG_DFL);
        setsid();
        if (e->dev[0]) {
            /* its own terminal (a virtual console): on 0, 1, 2 instead of init's console */
            int fd = open(e->dev, O_RDWR);
            if (fd < 0) { say("cannot open %s: %s\n", e->dev, strerror(errno)); _exit(127); }
            for (int i = 0; i < 3; i++) if (fd != i) dup2(fd, i);
            if (fd > 2) close(fd);
        }
        if (ioctl(0, TIOCSCTTY, 0) < 0 && errno != ENOTTY && errno != EPERM && errno != ENOSYS) {}
        tcsetpgrp(0, getpid());
        char *argv[MAX_ARGS + 1];
        char arg0[64];
        memcpy(argv, e->argv, sizeof argv);
        const char *prog = e->argv[0];
        if (prog[0] == '-') {
            /* login shell: run /bin/sh as "-sh" */
            prog++;
            const char *base = strrchr(prog, '/');
            snprintf(arg0, sizeof arg0, "-%s", base ? base + 1 : prog);
            argv[0] = arg0;
        }
        char *envp[] = { "PATH=/bin:/sbin:/usr/bin", "HOME=/root", "TERM=linux", "SHELL=/bin/sh",
                         "USER=root", "LOGNAME=root", 0 };
        if (chdir("/root") < 0 && chdir("/") < 0) {}
        execve(prog, argv, envp);
        say("cannot run %s: %s\n", prog, strerror(errno));
        _exit(127);
    }
    e->pid = pid;
    clock_gettime(CLOCK_MONOTONIC, &e->started);
    return pid;
}

static struct entry *find_entry(pid_t pid) {
    for (int i = 0; i < nentries; i++) if (entries[i].pid == pid) return &entries[i];
    return 0;
}

/* Wait for one child; returns its pid, 0 if interrupted, -1 if there are no children. */
static pid_t reap(int *status) {
    pid_t pid = waitpid(-1, status, 0);
    if (pid < 0) return errno == EINTR ? 0 : -1;
    return pid;
}

static void run_and_wait(struct entry *e) {
    if (start(e) < 0) return;
    for (;;) {
        int st;
        pid_t pid = reap(&st);
        if (pid < 0) break;
        if (pid == 0) { if (shutdown_request) return; continue; }
        if (pid == e->pid) {
            e->pid = 0;
            if (WIFSIGNALED(st)) say("%s: killed by signal %d\n", e->line, WTERMSIG(st));
            break;
        }
        struct entry *other = find_entry(pid);
        if (other) other->pid = 0;
        if (shutdown_request) return;        /* a signal came as that child ended */
    }
}

static long elapsed_ms(const struct timespec *a) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - a->tv_sec) * 1000 + (now.tv_nsec - a->tv_nsec) / 1000000;
}

static void respawn(struct entry *e) {
    if (elapsed_ms(&e->started) < 2000) {
        if (++e->failures >= 5) {
            /* something is wrong (a crashing shell): do not spin, wait a bit */
            say("'%s' keeps exiting; waiting 10 seconds before restarting it\n", e->line);
            struct timespec t = { 10, 0 };
            nanosleep(&t, 0);
            e->failures = 0;
        }
    } else {
        e->failures = 0;
    }
    start(e);
}

static int any_process_left(void) {
    struct k36_procinfo pi;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++)
        if (pi.pid != 1 && pi.state != (uint32_t)'Z' && pi.pid > 0) return 1;
    return 0;
}

static void do_shutdown(int how) {
    const char *what = how == (int)RB_HALT_SYSTEM ? "halt" : how == (int)RB_POWER_OFF ? "power off" : "reboot";
    say("the system is going down for %s\n", what);
    for (int i = 0; i < nentries; i++) if (entries[i].action == A_SHUTDOWN) run_and_wait(&entries[i]);
    signal(SIGCHLD, SIG_DFL);
    /* polite request, then force */
    kill(-1, SIGTERM);
    for (int ms = 0; ms < 2000; ms += 100) {
        while (waitpid(-1, 0, WNOHANG) > 0) {}
        if (errno == ECHILD && !any_process_left()) break;
        struct timespec t = { 0, 100 * 1000 * 1000 };
        nanosleep(&t, 0);
    }
    kill(-1, SIGKILL);
    while (waitpid(-1, 0, WNOHANG) > 0) {}
    /* /home (mounthome(8)) can only be unmounted now: until here a login shell had its
     * working directory there. Killed processes may need a moment to go. */
    for (int ms = 0; ms < 1000 && umount("/home") < 0 && errno == EBUSY; ms += 50) {
        struct timespec t = { 0, 50 * 1000 * 1000 };
        nanosleep(&t, 0);
        while (waitpid(-1, 0, WNOHANG) > 0) {}
    }
    say("syncing disks\n");
    sync();
    if (umount("/") < 0 && errno != EBUSY && errno != EINVAL && errno != ENOSYS) {}
    reboot(how);
    say("reboot(2) failed: %s; halting here\n", strerror(errno));
    for (;;) pause();
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    if (getpid() != 1) {
        fprintf(stderr, "init: must run as process 1 (use halt, reboot or poweroff to talk to init)\n");
        return 1;
    }
    setup_console();
    setsid();                                /* fails harmlessly if already a session leader */
    if (ioctl(0, TIOCSCTTY, 0) < 0) {}
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;               /* no SA_RESTART: waitpid returns EINTR */
    sigaction(SIGTERM, &sa, 0);
    sigaction(SIGUSR1, &sa, 0);
    sigaction(SIGUSR2, &sa, 0);
    sigaction(SIGINT, &sa, 0);
    signal(SIGHUP, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    umask(022);
    if (chdir("/") < 0) {}
    say("kern36 init starting\n");
    set_hostname();
    load_inittab();
    for (int i = 0; i < nentries && !shutdown_request; i++)
        if (entries[i].action == A_SYSINIT) run_and_wait(&entries[i]);
    for (int i = 0; i < nentries && !shutdown_request; i++)
        if (entries[i].action == A_WAIT) run_and_wait(&entries[i]);
    for (int i = 0; i < nentries && !shutdown_request; i++)
        if (entries[i].action == A_ONCE || entries[i].action == A_RESPAWN) start(&entries[i]);
    for (;;) {
        if (shutdown_request) do_shutdown(shutdown_request);
        int st;
        pid_t pid = reap(&st);
        if (pid == 0) continue;                       /* a signal: check shutdown_request */
        if (pid < 0) {                                /* no children at all */
            struct timespec t = { 1, 0 };
            nanosleep(&t, 0);
            continue;
        }
        struct entry *e = find_entry(pid);
        if (!e) continue;                             /* an orphan: reaped, nothing else */
        e->pid = 0;
        if (e->action == A_RESPAWN && !shutdown_request) respawn(e);
    }
}
