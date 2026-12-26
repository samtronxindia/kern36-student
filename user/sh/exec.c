/* exec.c - the executor: runs syntax trees.
 *
 * A PIPELINE  a | b | c  is run like this (see docs/userland.md for a worked example):
 *   for each command: pipe() (except after the last), fork(); in the child: put itself in
 *   the job's process group, dup2() the read end of the previous pipe onto 0 and the write
 *   end of the next pipe onto 1, close every other pipe descriptor, apply its own
 *   redirections, and execve() the program (or run the builtin / compound command and
 *   exit). The parent closes its copies of the pipe ends as it goes, so each pipe ends up
 *   with exactly one reader and one writer, and the reader sees end-of-file when the writer
 *   exits. In an interactive shell the job's process group is made the terminal's
 *   foreground group (tcsetpgrp), so Ctrl+C sends SIGINT to the job, not to the shell; the
 *   shell waits for every process of the job and then takes the terminal back.
 * A simple command that is not part of a pipeline is a pipeline of one. Builtins,
 * function calls and { ...; } groups outside pipelines run inside the shell process, with
 * redirections applied temporarily (the original descriptors are saved and restored).
 */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <sys/wait.h>

struct shell sh;

void sh_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fflush(stdout);
    if (sh.source && !sh.interactive) fprintf(stderr, "sh: %s: line %d: ", sh.source, sh.lineno);
    else fputs("sh: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

_Noreturn void sh_exit(int status) {
    if (sh.exit_trap && !sh.in_subshell) {
        char *t = sh.exit_trap;
        sh.exit_trap = 0;
        int saved = sh.status;
        sh.status = status;
        parse_and_run_string(t, "trap");
        sh.status = saved;
        free(t);
    }
    if (!sh.in_subshell) le_restore_terminal();
    fflush(stdout);
    fflush(stderr);
    _exit(status & 0xff);
}

/* ---- descriptor helpers ------------------------------------------------------------------ */
/* Copy fd to a descriptor >= 10 that is closed on exec (so commands never see it). */
static int save_fd(int fd) {
    int c = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    if (c < 0 && errno == EINVAL) {
        c = fcntl(fd, F_DUPFD, 10);
        if (c >= 0) fcntl(c, F_SETFD, FD_CLOEXEC);
    }
    return c;
}

static void remember(struct redir_save *save, int fd) {
    if (!save) return;
    for (int i = 0; i < save->n; i++) if (save->s[i].fd == fd) return;
    if (save->n >= 16) return;
    errno = 0;
    int copy = save_fd(fd);           /* -1 with EBADF: fd was closed; close it again later */
    save->s[save->n].fd = fd;
    save->s[save->n].copy = copy;
    save->n++;
}

void restore_redirs(struct redir_save *save) {
    fflush(stdout);
    fflush(stderr);
    for (int i = save->n - 1; i >= 0; i--) {
        if (save->s[i].copy >= 0) {
            dup2(save->s[i].copy, save->s[i].fd);
            close(save->s[i].copy);
        } else {
            close(save->s[i].fd);
        }
    }
    save->n = 0;
}

/* A here-document becomes the read end of a pipe. Small bodies are written straight
 * into the pipe; larger ones by a helper child, so the shell never blocks on a full pipe. */
static int heredoc_fd(const char *body) {
    int p[2];
    if (pipe(p) < 0) return -1;
    size_t len = strlen(body);
    if (len <= 512) {
        if (len && write(p[1], body, len) < 0) { close(p[0]); close(p[1]); return -1; }
        close(p[1]);
        return p[0];
    }
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        close(p[0]);
        signal(SIGPIPE, SIG_DFL);
        const char *s = body;
        while (len) {
            ssize_t w = write(p[1], s, len);
            if (w < 0) { if (errno == EINTR) continue; break; }
            s += w;
            len -= (size_t)w;
        }
        _exit(0);
    }
    close(p[1]);
    return p[0];
}

static int all_digits(const char *s) {
    if (!*s) return 0;
    for (; *s; s++) if (*s < '0' || *s > '9') return 0;
    return 1;
}

static int move_fd(int from, int to) {
    if (from == to) return 0;
    if (dup2(from, to) < 0) return -1;
    close(from);
    return 0;
}

int apply_redirs(struct redir *r, struct redir_save *save) {
    fflush(stdout);
    fflush(stderr);
    for (; r; r = r->next) {
        int fd = -1;
        char *target = 0;
        if (r->type == R_HEREDOC) {
            char *body = r->heredoc_expand ? expand_heredoc(r->heredoc ? r->heredoc : "")
                                           : xstrdup(r->heredoc ? r->heredoc : "");
            if (!body) return -1;
            if (r->strip_tabs) { /* tabs were stripped when the body was read */ }
            fd = heredoc_fd(body);
            free(body);
            if (fd < 0) { sh_error("here-document: %s", strerror(errno)); return -1; }
            remember(save, r->fd);
            if (move_fd(fd, r->fd) < 0) { sh_error("%d: %s", r->fd, strerror(errno)); return -1; }
            continue;
        }
        if (r->type == R_DUPIN || r->type == R_DUPOUT) {
            target = expand_str(r->word);
            if (!target) return -1;
            if (!strcmp(target, "-")) {
                remember(save, r->fd);
                close(r->fd);
                free(target);
                continue;
            }
            if (all_digits(target)) {
                int src = atoi(target);
                if (fcntl(src, F_GETFD) < 0) {
                    sh_error("%s: bad file descriptor", target);
                    free(target);
                    return -1;
                }
                if (src != r->fd) {
                    remember(save, r->fd);
                    if (dup2(src, r->fd) < 0) { sh_error("%d: %s", r->fd, strerror(errno)); free(target); return -1; }
                }
                free(target);
                continue;
            }
            if (r->type == R_DUPIN) { sh_error("%s: ambiguous redirect", target); free(target); return -1; }
            /* ">& file" means "&> file" (bash) */
        } else {
            struct strvec f = { 0, 0, 0 };
            if (expand_word(r->word, &f) < 0) { sv_free(&f); return -1; }
            if (f.n != 1) {
                sh_error("%s: ambiguous redirect", r->word);
                sv_free(&f);
                return -1;
            }
            target = f.v[0];
            free(f.v);
        }
        int flags;
        switch (r->type) {
        case R_IN: flags = O_RDONLY; break;
        case R_OUT: case R_CLOBBER: case R_BOTH: case R_DUPOUT: flags = O_WRONLY | O_CREAT | O_TRUNC; break;
        case R_APPEND: case R_BOTHAPP: flags = O_WRONLY | O_CREAT | O_APPEND; break;
        case R_RDWR: flags = O_RDWR | O_CREAT; break;
        default: flags = O_RDONLY; break;
        }
        fd = open(target, flags, 0666);
        if (fd < 0) {
            sh_error("%s: %s", target, strerror(errno));
            free(target);
            return -1;
        }
        free(target);
        if (r->type == R_BOTH || r->type == R_BOTHAPP || r->type == R_DUPOUT) {
            remember(save, 1);
            remember(save, 2);
            if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0) { sh_error("dup2: %s", strerror(errno)); close(fd); return -1; }
            if (fd != 1 && fd != 2) close(fd);
            continue;
        }
        remember(save, r->fd);
        if (move_fd(fd, r->fd) < 0) { sh_error("%d: %s", r->fd, strerror(errno)); close(fd); return -1; }
    }
    return 0;
}

/* ---- finding programs ------------------------------------------------------------------- */
/* 0: found (path in out); -1: not found; -2: found but not executable. */
int find_command(const char *name, char *out, size_t cap) {
    const char *path = var_get("PATH");
    if (!path) path = "/bin:/usr/bin:/sbin";
    int noexec = 0;
    for (const char *p = path;;) {
        const char *e = strchr(p, ':');
        size_t dl = e ? (size_t)(e - p) : strlen(p);
        if (dl + strlen(name) + 2 <= cap) {
            if (dl) { memcpy(out, p, dl); out[dl] = '/'; strcpy(out + dl + 1, name); }
            else strcpy(out, name);
            struct stat st;
            if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
                if (access(out, X_OK) == 0) return 0;
                noexec = 1;
            }
        }
        if (!e) break;
        p = e + 1;
    }
    return noexec ? -2 : -1;
}

/* In a child: replace this process with the program. Never returns. */
static _Noreturn void do_exec(char **argv) {
    char path[1024];
    const char *prog = argv[0];
    if (!strchr(prog, '/')) {
        int r = find_command(prog, path, sizeof path);
        if (r == -1) {
            fprintf(stderr, "sh: %s: command not found\n", prog);
            sh_exit(127);
        }
        prog = path;
    }
    execve(prog, argv, var_environ());
    int e = errno;
    if (e == ENOEXEC) {
        /* No #! line and not a binary: run it as a shell script in this child. */
        int argc = 0;
        while (argv[argc]) argc++;
        pos_set(argc - 1, argv + 1);
        sh.arg0 = xstrdup(prog);
        sh_exit(source_file(prog, 0));
    }
    struct stat st;
    if (e == EACCES && stat(prog, &st) == 0 && S_ISDIR(st.st_mode)) e = EISDIR;
    fprintf(stderr, "sh: %s: %s\n", argv[0], strerror(e));
    sh_exit(e == ENOENT ? 127 : 126);
}

/* ---- jobs ------------------------------------------------------------------------------------ */
struct job {
    int id;
    pid_t pgid;
    int npids;
    pid_t pids[64];
    int status[64];
    char done[64];
    char *text;
    int bg;
    int stopped;
    int notified;
    struct job *next;
};
static struct job *jobs;

static struct job *job_new(const char *text, int bg) {
    struct job *j = calloc(1, sizeof *j);
    if (!j) { fputs("sh: out of memory\n", stderr); _exit(2); }
    int id = 1;
    for (struct job *k = jobs; k; k = k->next) if (k->id >= id) id = k->id + 1;
    j->id = id;
    j->text = xstrdup(text ? text : "");
    j->bg = bg;
    return j;
}

static void job_link(struct job *j) {
    struct job **pp = &jobs;
    while (*pp) pp = &(*pp)->next;
    *pp = j;
}

static void job_free(struct job *j) {
    for (struct job **pp = &jobs; *pp; pp = &(*pp)->next)
        if (*pp == j) { *pp = j->next; break; }
    free(j->text);
    free(j);
}

static int job_done(struct job *j) {
    for (int i = 0; i < j->npids; i++) if (!j->done[i]) return 0;
    return 1;
}

static int status_code(int st) {
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    if (WIFSTOPPED(st)) return 128 + WSTOPSIG(st);
    return 1;
}

static int job_status(struct job *j) { return j->npids ? status_code(j->status[j->npids - 1]) : 0; }

/* Record the status of a child that waitpid() returned. */
static void note_child(pid_t pid, int st) {
    for (struct job *j = jobs; j; j = j->next)
        for (int i = 0; i < j->npids; i++)
            if (j->pids[i] == pid) {
                if (WIFSTOPPED(st)) { j->stopped = 1; j->status[i] = st; return; }
                j->done[i] = 1;
                j->status[i] = st;
                return;
            }
}

static void describe(struct job *j, char *buf, size_t cap) {
    int st = j->status[j->npids - 1];
    if (j->stopped) snprintf(buf, cap, "Stopped");
    else if (WIFSIGNALED(st)) snprintf(buf, cap, "%s%s", strsignal(WTERMSIG(st)), WCOREDUMP(st) ? " (core dumped)" : "");
    else if (WEXITSTATUS(st)) snprintf(buf, cap, "Exit %d", WEXITSTATUS(st));
    else snprintf(buf, cap, "Done");
}

/* Wait for a foreground job. Returns its status ($?). */
static int wait_job(struct job *j) {
    for (int i = 0; i < j->npids; i++) {
        while (!j->done[i] && !j->stopped) {
            int st;
            pid_t r = waitpid(j->pids[i], &st, sh.monitor ? WUNTRACED : 0);
            if (r < 0) {
                if (errno == EINTR) continue;
                j->done[i] = 1;          /* ECHILD: already gone */
                break;
            }
            note_child(r, st);
        }
    }
    int st = job_status(j);
    if (j->stopped) {
        fprintf(stderr, "\n[%d]+  Stopped                 %s\n", j->id, j->text);
        j->bg = 1;
        return 128 + SIGTSTP;
    }
    /* "Segmentation fault" etc. for a foreground job killed by a signal (not SIGINT/PIPE) */
    int last = j->status[j->npids - 1];
    if (WIFSIGNALED(last) && WTERMSIG(last) != SIGINT && WTERMSIG(last) != SIGPIPE) {
        fprintf(stderr, "%s%s\n", strsignal(WTERMSIG(last)), WCOREDUMP(last) ? " (core dumped)" : "");
    } else if (WIFSIGNALED(last) && WTERMSIG(last) == SIGINT && sh.interactive) {
        fputc('\n', stderr);
    }
    return st;
}

void jobs_reap(int report) {
    int st;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG | (sh.monitor ? WUNTRACED : 0))) > 0) note_child(pid, st);
    for (struct job *j = jobs, *next; j; j = next) {
        next = j->next;
        if (!job_done(j)) continue;
        if (report && sh.interactive && j->bg) {
            char d[64];
            describe(j, d, sizeof d);
            fprintf(stderr, "[%d]+  %-24s%s\n", j->id, d, j->text);
            job_free(j);
        }
        /* otherwise finished jobs stay: until the next prompt reports them (interactive),
         * "jobs" lists them, or "wait" collects their status */
    }
}

int jobs_count(void) {
    int n = 0;
    for (struct job *j = jobs; j; j = j->next) n++;
    return n;
}

void jobs_print(void) {
    jobs_reap(0);
    for (struct job *j = jobs; j; j = j->next) {
        char d[64];
        if (job_done(j)) describe(j, d, sizeof d);
        else snprintf(d, sizeof d, j->stopped ? "Stopped" : "Running");
        printf("[%d]%c  %-24s%s\n", j->id, j->next ? ' ' : '+', d, j->text);
    }
    for (struct job *j = jobs, *next; j; j = next) {   /* finished jobs have been reported */
        next = j->next;
        if (job_done(j)) job_free(j);
    }
}

static struct job *job_find(const char *spec) {
    if (!spec || !strcmp(spec, "%") || !strcmp(spec, "%%") || !strcmp(spec, "%+")) {
        struct job *last = 0;
        for (struct job *j = jobs; j; j = j->next) last = j;
        return last;
    }
    if (spec[0] == '%') {
        int id = atoi(spec + 1);
        for (struct job *j = jobs; j; j = j->next) if (j->id == id) return j;
        return 0;
    }
    pid_t pid = atoi(spec);
    for (struct job *j = jobs; j; j = j->next)
        for (int i = 0; i < j->npids; i++) if (j->pids[i] == pid) return j;
    return 0;
}

int job_pid_from_spec(const char *spec) {
    struct job *j = job_find(spec);
    return j ? -j->pgid : 0;
}

/* wait for everything; returns 0 like POSIX "wait" without operands */
int jobs_wait_all(void) {
    for (;;) {
        int st;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) {
            if (errno == EINTR) { if (sh.interrupted) return 130; continue; }
            break;
        }
        note_child(pid, st);
        if (sh.interrupted) return 130;      /* ^C as a child ended: waitpid gave the child */
    }
    for (struct job *j = jobs, *next; j; j = next) {
        next = j->next;
        if (job_done(j)) job_free(j);
    }
    return 0;
}

int jobs_wait_pid(pid_t pid) {
    struct job *j = 0;
    char spec[24];
    snprintf(spec, sizeof spec, "%d", (int)pid);
    j = job_find(spec);
    if (!j) {
        int st;
        if (waitpid(pid, &st, 0) == pid) return status_code(st);
        return 127;
    }
    while (!job_done(j)) {
        int st;
        pid_t r = waitpid(-1, &st, 0);
        if (r < 0) {
            if (errno == EINTR) { if (sh.interrupted) return 130; continue; }
            break;
        }
        note_child(r, st);
        if (sh.interrupted && !job_done(j)) return 130;
    }
    int status = 127;
    for (int i = 0; i < j->npids; i++) if (j->pids[i] == pid) status = status_code(j->status[i]);
    if (j->pids[j->npids - 1] == pid || job_done(j)) {
        if (j->pids[j->npids - 1] != pid) status = job_status(j);
        job_free(j);
    }
    return status;
}

/* fg/bg: continue a stopped job (or bring a running one to the foreground). */
int jobs_fg(const char *spec, int bg) {
    struct job *j = job_find(spec);
    if (!j) { sh_error("%s: no such job", spec ? spec : "current"); return 1; }
    if (bg) {
        j->stopped = 0;
        j->bg = 1;
        kill(-j->pgid, SIGCONT);
        printf("[%d]+ %s &\n", j->id, j->text);
        return 0;
    }
    printf("%s\n", j->text);
    fflush(stdout);
    if (sh.monitor && sh.tty_fd >= 0) tcsetpgrp(sh.tty_fd, j->pgid);
    j->stopped = 0;
    j->bg = 0;
    kill(-j->pgid, SIGCONT);
    int st = wait_job(j);
    if (sh.monitor && sh.tty_fd >= 0) tcsetpgrp(sh.tty_fd, sh.pgid);
    if (job_done(j)) job_free(j);
    return st;
}

/* ---- running commands in child processes ------------------------------------------------------ */
/* Everything a forked child must do before running its part of a job. */
static void child_setup(pid_t pgid, int foreground) {
    sh.in_subshell++;
    if (sh.monitor) {
        setpgid(0, pgid);                      /* pgid 0: become the group's leader */
        if (foreground && sh.tty_fd >= 0) tcsetpgrp(sh.tty_fd, pgid ? pgid : getpid());
    }
    if (sh.interactive) {
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
    }
    /* traps are not inherited (ignored signals stay ignored) */
    for (int i = 1; i < 32; i++)
        if (sh.traps[i]) {
            if (sh.traps[i][0]) signal(i, SIG_DFL);
            free(sh.traps[i]);
            sh.traps[i] = 0;
        }
    free(sh.exit_trap);
    sh.exit_trap = 0;
    sh.interactive = 0;
    sh.monitor = 0;
    jobs = 0;   /* the child has no jobs of its own (the list is the parent's) */
}

/* Run cmds[0] | cmds[1] | ... as one job. */
static int run_pipeline(struct node **cmds, int n, int bg, const char *text) {
    struct job *j = job_new(text, bg);
    int prev = -1;
    pid_t pgid = 0;
    for (int i = 0; i < n; i++) {
        int p[2] = { -1, -1 };
        if (i < n - 1 && pipe(p) < 0) {
            sh_error("pipe: %s", strerror(errno));
            break;
        }
        fflush(stdout);
        fflush(stderr);
        pid_t pid = fork();
        if (pid < 0) {
            sh_error("fork: %s", strerror(errno));
            if (p[0] >= 0) { close(p[0]); close(p[1]); }
            break;
        }
        if (pid == 0) {
            child_setup(pgid, !bg);
            if (bg && i == 0 && !sh.interactive && prev < 0) {
                /* POSIX: without job control an asynchronous list reads /dev/null */
                int dn = open("/dev/null", O_RDONLY);
                if (dn >= 0) move_fd(dn, 0);
            }
            if (prev >= 0) move_fd(prev, 0);
            if (p[1] >= 0) {
                close(p[0]);
                move_fd(p[1], 1);
            }
            int st = exec_node(cmds[i], EX_NOFORK);
            sh_exit(st);
        }
        if (!pgid) pgid = pid;
        if (sh.monitor) setpgid(pid, pgid);  /* also in the parent: no race with tcsetpgrp */
        if (j->npids < 64) j->pids[j->npids++] = pid;
        if (prev >= 0) close(prev);
        if (p[1] >= 0) close(p[1]);
        prev = p[0];
    }
    if (prev >= 0) close(prev);
    j->pgid = pgid;
    if (!j->npids) { free(j->text); free(j); return 1; }
    job_link(j);
    if (bg) {
        sh.last_bg = j->pids[j->npids - 1];
        if (sh.interactive) fprintf(stderr, "[%d] %d\n", j->id, (int)sh.last_bg);
        return 0;
    }
    if (sh.monitor && sh.tty_fd >= 0) tcsetpgrp(sh.tty_fd, pgid);
    int st = wait_job(j);
    if (sh.monitor && sh.tty_fd >= 0) tcsetpgrp(sh.tty_fd, sh.pgid);
    if (job_done(j)) job_free(j);
    return st;
}

/* ---- simple commands ---------------------------------------------------------------------- */
static void xtrace(char **argv, char **assigns, int nassigns) {
    const char *ps4 = var_get("PS4");
    fflush(stdout);
    fputs(ps4 ? ps4 : "+ ", stderr);
    int first = 1;
    for (int i = 0; i < nassigns; i++) { fprintf(stderr, "%s%s", first ? "" : " ", assigns[i]); first = 0; }
    for (int i = 0; argv && argv[i]; i++) {
        const char *a = argv[i];
        int q = !*a || strpbrk(a, " \t\n'\"\\$`*?[]|&;<>(){}#~") != 0;
        fprintf(stderr, "%s%s%s%s", first ? "" : " ", q ? "'" : "", a, q ? "'" : "");
        first = 0;
    }
    fputc('\n', stderr);
}

/* Expanded "NAME=value" assignments of a command. */
struct assigned { char *name, *value; };

/* With set_now, each variable is assigned as soon as it is expanded, so a later
 * assignment can use an earlier one (a=1 b=$a). */
static int expand_assigns(struct node *n, struct assigned *out, int set_now) {
    for (int i = 0; i < n->nassigns; i++) {
        char *eq = strchr(n->assigns[i], '=');
        out[i].name = xstrndup(n->assigns[i], (size_t)(eq - n->assigns[i]));
        out[i].value = expand_str(eq + 1);
        if (!out[i].value) {
            for (int k = 0; k <= i; k++) { free(out[k].name); free(out[k].value); }
            return -1;
        }
        if (set_now && var_set(out[i].name, out[i].value, 0) < 0) {
            for (int k = 0; k <= i; k++) { free(out[k].name); free(out[k].value); }
            return -2;
        }
    }
    return 0;
}

static void free_assigns(struct assigned *a, int n) {
    for (int i = 0; i < n; i++) { free(a[i].name); free(a[i].value); }
}

/* Function bodies being executed, so that redefining or unsetting a function while it
 * runs does not free the tree under our feet. */
static const struct node *running[1000];

int func_running(const struct node *body) {
    for (int i = 0; i < sh.func_depth; i++) if (running[i] == body) return 1;
    return 0;
}

static int run_function(struct node *body, int argc, char **argv) {
    if (sh.func_depth >= 1000) { sh_error("%s: maximum function nesting level exceeded", argv[0]); return 2; }
    running[sh.func_depth] = body;
    struct posparams saved = pos;
    pos.n = 0;
    pos.v = 0;
    pos_set(argc - 1, argv + 1);
    var_push_scope();
    sh.func_depth++;
    int saved_loop = sh.loop_depth;
    sh.loop_depth = 0;
    int st = exec_node(body, 0);
    sh.loop_depth = saved_loop;
    sh.func_depth--;
    sh.returning = 0;
    var_pop_scope();
    pos_free(&pos);
    pos = saved;
    return st;
}

static int exec_simple(struct node *n, int flags) {
    struct strvec args = { 0, 0, 0 };
    int saved_status = sh.status;
    int cmdsubs_before = sh.cmdsubs;  /* a command of assignments only gets the status of
                                         its last command substitution, if any */
    for (int i = 0; i < n->nwords; i++) {
        if (expand_word(n->words[i], &args) < 0) {
            sv_free(&args);
            if (!sh.interactive) sh_exit(1);
            return 1;
        }
    }
    struct assigned *as = n->nassigns ? xmalloc(sizeof *as * (size_t)n->nassigns) : 0;
    int ar = as ? expand_assigns(n, as, args.n == 0) : 0;
    if (ar < 0) {
        free(as);
        sv_free(&args);
        if (ar == -1 && !sh.interactive) sh_exit(1);
        return 1;
    }
    int cmdsub_status = sh.cmdsubs != cmdsubs_before ? sh.status : 0;
    sh.status = saved_status;
    if (sh.xtrace) xtrace(args.v, n->assigns, n->nassigns);

    /* Assignments only (and maybe redirections): they change the shell itself. */
    if (args.n == 0) {
        int st = cmdsub_status;   /* (the variables were set by expand_assigns) */
        free_assigns(as, n->nassigns);
        free(as);
        if (n->redirs) {
            struct redir_save save = { .n = 0 };
            if (apply_redirs(n->redirs, &save) < 0) st = 1;
            restore_redirs(&save);
        }
        sv_free(&args);
        return st;
    }

    char **argv = args.v;
    int argc = args.n;
    if (argc == 1 && !strcmp(argv[0], "exec")) {
        /* "exec >file": the redirections stay in effect for the rest of the shell */
        int st = apply_redirs(n->redirs, 0) < 0 ? 1 : 0;
        free_assigns(as, n->nassigns);
        free(as);
        sv_free(&args);
        if (st && !sh.interactive) sh_exit(1);
        return st;
    }
    const struct builtin *bi = builtin_find(argv[0]);
    struct node *fn = (bi && bi->special) ? 0 : func_get(argv[0]);
    int st;
    if (bi || fn) {
        /* Runs in the shell process: redirections and (for regular builtins and
         * functions) assignments last only for this command. */
        struct redir_save save = { .n = 0 };
        struct { char *name, *old; int flags, existed; } *undo = 0;
        int nundo = 0;
        if (apply_redirs(n->redirs, &save) < 0) {
            restore_redirs(&save);
            free_assigns(as, n->nassigns);
            free(as);
            sv_free(&args);
            if (bi && bi->special && !sh.interactive) sh_exit(1);
            return 1;
        }
        if (n->nassigns) {
            undo = xmalloc(sizeof *undo * (size_t)n->nassigns);
            for (int i = 0; i < n->nassigns; i++) {
                if (!(bi && bi->special)) {
                    const char *old = var_get(as[i].name);
                    undo[nundo].name = xstrdup(as[i].name);
                    undo[nundo].old = old ? xstrdup(old) : 0;
                    undo[nundo].existed = old != 0;
                    undo[nundo].flags = var_flags(as[i].name);
                    nundo++;
                    var_set(as[i].name, as[i].value, V_EXPORT);
                } else {
                    var_set(as[i].name, as[i].value, 0);
                }
            }
        }
        if (fn) st = run_function(fn, argc, argv);
        else st = bi->fn(argc, argv);
        fflush(stdout);
        for (int i = nundo - 1; i >= 0; i--) {
            if (undo[i].existed) {
                var_set(undo[i].name, undo[i].old, 0);
                if (!(undo[i].flags & V_EXPORT)) {
                    /* drop the temporary export flag */
                    char *v = xstrdup(undo[i].old);
                    var_unset(undo[i].name);
                    var_set(undo[i].name, v, undo[i].flags);
                    free(v);
                }
            } else {
                var_unset(undo[i].name);
            }
            free(undo[i].name);
            free(undo[i].old);
        }
        free(undo);
        restore_redirs(&save);
        free_assigns(as, n->nassigns);
        free(as);
        sv_free(&args);
        return st;
    }

    /* An external program. */
    if (flags & EX_NOFORK) {
        if (apply_redirs(n->redirs, 0) < 0) sh_exit(1);
        for (int i = 0; i < n->nassigns; i++) var_set(as[i].name, as[i].value, V_EXPORT);
        do_exec(argv);
    }
    /* Fork a pipeline of one; the child gets here again with EX_NOFORK. To avoid
     * expanding the words twice, the child re-runs a copy of this command whose words
     * are the already expanded fields. */
    struct node tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.type = N_CMD;
    tmp.lineno = n->lineno;
    tmp.redirs = n->redirs;
    /* quote each field so the child's expansion gives it back unchanged */
    char **qwords = xmalloc(sizeof *qwords * (size_t)(argc + 1));
    for (int i = 0; i < argc; i++) {
        struct strbuf b = { 0, 0, 0 };
        sb_putc(&b, '\'');
        for (const char *s = argv[i]; *s; s++) {
            if (*s == '\'') sb_puts(&b, "'\\''");
            else sb_putc(&b, *s);
        }
        sb_putc(&b, '\'');
        qwords[i] = sb_take(&b);
    }
    qwords[argc] = 0;
    char **qassigns = 0;
    if (n->nassigns) {
        qassigns = xmalloc(sizeof *qassigns * (size_t)(n->nassigns + 1));
        for (int i = 0; i < n->nassigns; i++) {
            struct strbuf b = { 0, 0, 0 };
            sb_puts(&b, as[i].name);
            sb_puts(&b, "='");
            for (const char *s = as[i].value; *s; s++) {
                if (*s == '\'') sb_puts(&b, "'\\''");
                else sb_putc(&b, *s);
            }
            sb_putc(&b, '\'');
            qassigns[i] = sb_take(&b);
        }
        qassigns[n->nassigns] = 0;
    }
    tmp.words = qwords;
    tmp.nwords = argc;
    tmp.assigns = qassigns;
    tmp.nassigns = n->nassigns;
    struct node *p = &tmp;
    int saved_x = sh.xtrace;
    sh.xtrace = 0;  /* already traced */
    st = run_pipeline(&p, 1, 0, argv[0]);
    sh.xtrace = saved_x;
    for (int i = 0; i < argc; i++) free(qwords[i]);
    free(qwords);
    for (int i = 0; i < n->nassigns; i++) free(qassigns[i]);
    free(qassigns);
    free_assigns(as, n->nassigns);
    free(as);
    sv_free(&args);
    return st;
}

/* ---- compound commands ---------------------------------------------------------------------- */
static int loop_control(void) {
    /* after a loop body: 1 = leave the loop, 0 = go on */
    if (sh.breaking) { sh.breaking--; return 1; }
    if (sh.continuing) { sh.continuing--; return sh.continuing > 0; }
    return sh.returning || sh.interrupted;
}

static int cond(struct node *n) {
    sh.cond_depth++;
    int st = exec_node(n, 0);
    sh.cond_depth--;
    return st;
}

static int exec_loop(struct node *n) {
    int st = 0;
    sh.loop_depth++;
    for (;;) {
        int c = cond(n->a);
        if (sh.breaking || sh.continuing || sh.returning || sh.interrupted) {
            if (loop_control()) break;
            continue;
        }
        if ((n->type == N_WHILE) != (c == 0)) break;
        st = exec_node(n->b, 0);
        if (loop_control()) break;
        run_pending_traps();
    }
    sh.loop_depth--;
    return st;
}

static int exec_for(struct node *n) {
    struct strvec items = { 0, 0, 0 };
    if (n->has_in) {
        for (int i = 0; i < n->nwords; i++)
            if (expand_word(n->words[i], &items) < 0) { sv_free(&items); return 1; }
    } else {
        for (int i = 0; i < pos.n; i++) sv_push(&items, xstrdup(pos.v[i]));
    }
    int st = 0;
    sh.loop_depth++;
    for (int i = 0; i < items.n; i++) {
        if (var_set(n->name, items.v[i], 0) < 0) { st = 1; break; }
        st = exec_node(n->b, 0);
        if (loop_control()) break;
        run_pending_traps();
    }
    sh.loop_depth--;
    sv_free(&items);
    return st;
}

static int exec_case(struct node *n) {
    char *word = expand_str(n->name);
    if (!word) return 1;
    int st = 0;
    for (struct case_item *ci = n->cases; ci; ci = ci->next) {
        for (int i = 0; i < ci->npatterns; i++) {
            char *pat = expand_pattern(ci->patterns[i]);
            if (!pat) continue;
            int m = fnmatch(pat, word, 0) == 0;
            free(pat);
            if (m) {
                free(word);
                return ci->body ? exec_node(ci->body, 0) : 0;
            }
        }
    }
    free(word);
    return st;
}

/* Run a compound command with its redirections applied for its duration. */
static int with_redirs(struct node *n, int (*fn)(struct node *), struct node *arg) {
    if (!n->redirs) return fn(arg);
    struct redir_save save = { .n = 0 };
    int st;
    if (apply_redirs(n->redirs, &save) < 0) st = 1;
    else st = fn(arg);
    restore_redirs(&save);
    return st;
}

static int exec_if(struct node *n) {
    int c = cond(n->a);
    if (sh.breaking || sh.continuing || sh.returning) return c;
    if (c == 0) return exec_node(n->b, 0);
    if (n->c) return exec_node(n->c, 0);
    return 0;
}

static int exec_group(struct node *n) { return exec_node(n->a, 0); }

int exec_node(struct node *n, int flags) {
    if (!n) return 0;
    if (sh.interrupted && sh.interactive) return 130;
    if (sh.noexec && n->type != N_SEQ) return 0;
    int st = 0;
    sh.lineno = n->lineno ? n->lineno : sh.lineno;
    switch (n->type) {
    case N_CMD:
        st = exec_simple(n, flags);
        break;
    case N_PIPE:
        st = run_pipeline(n->kids, n->nkids, 0, n->text);
        break;
    case N_NOT:
        st = !cond(n->a);
        sh.status = st;
        return st;
    case N_AND:
    case N_OR:
        st = cond(n->a);
        sh.status = st;
        if (sh.breaking || sh.continuing || sh.returning) return st;
        if ((n->type == N_AND) == (st == 0)) st = exec_node(n->b, flags);
        sh.status = st;
        return st;
    case N_SEQ:
        st = exec_node(n->a, flags & ~EX_NOFORK);
        sh.status = st;
        if (sh.breaking || sh.continuing || sh.returning || (sh.interrupted && sh.interactive)) return st;
        st = exec_node(n->b, flags);
        sh.status = st;
        return st;
    case N_BG:
        if (n->a->type == N_PIPE) st = run_pipeline(n->a->kids, n->a->nkids, 1, n->text);
        else st = run_pipeline(&n->a, 1, 1, n->text);
        break;
    case N_SUBSHELL:
        if (flags & EX_NOFORK) {
            /* we are already a child process: run the list right here */
            if (apply_redirs(n->redirs, 0) < 0) sh_exit(1);
            st = exec_node(n->a, 0);
            sh_exit(st);
        } else {
            struct node *self = n;
            st = run_pipeline(&self, 1, 0, "( ... )");
        }
        break;
    case N_GROUP:
        st = with_redirs(n, exec_group, n);
        break;
    case N_IF:
        st = with_redirs(n, exec_if, n);
        break;
    case N_WHILE:
    case N_UNTIL:
        st = with_redirs(n, exec_loop, n);
        break;
    case N_FOR:
        st = with_redirs(n, exec_for, n);
        break;
    case N_CASE:
        st = with_redirs(n, exec_case, n);
        break;
    case N_FUNC:
        func_set(n->name, node_copy(n->a));
        st = 0;
        break;
    }
    sh.status = st;
    if (st != 0 && sh.errexit && sh.cond_depth == 0 &&
        (n->type == N_CMD || n->type == N_PIPE || n->type == N_SUBSHELL) && !sh.returning)
        sh_exit(st);
    if (n->type == N_CMD) run_pending_traps();
    return st;
}

int run_tree(struct node *n) {
    sh.interrupted = 0;
    int st = exec_node(n, 0);
    sh.breaking = sh.continuing = 0;
    if (!sh.interactive) jobs_reap(0);
    return st;
}

/* ---- traps -------------------------------------------------------------------------------- */
void run_pending_traps(void) {
    for (int i = 1; i < 32; i++) {
        if (!sh.trap_pending[i]) continue;
        sh.trap_pending[i] = 0;
        if (sh.traps[i] && sh.traps[i][0]) {
            int saved = sh.status;
            parse_and_run_string(sh.traps[i], "trap");
            sh.status = saved;
        }
    }
}
