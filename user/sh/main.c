/* main.c - the shell's start-up and its read-parse-execute loop.
 *
 *   sh                      interactive if standard input and error are terminals
 *   sh -c 'COMMANDS' [NAME [ARGS]]
 *   sh FILE [ARGS]          run a script ($0 = FILE, $1... = ARGS)
 *   sh -s [ARGS]            read commands from standard input
 *   options: -i interactive, -l login (also when argv[0] starts with '-'), -e -x -u -f -v -n
 *
 * A login shell first runs /etc/profile and then $HOME/.profile; an interactive shell then
 * runs the file named by $ENV, if any. */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>

int set_option(char letter, const char *name, int on);

static void on_sigint(int sig) {
    (void)sig;
    sh.interrupted = 1;
    sh.trap_pending[SIGINT] = sh.traps[SIGINT] != 0;
}

/* ---- reading input --------------------------------------------------------------------------- */
/* Read one line (with its newline) from fd, a byte at a time so that commands run by the
 * script see the rest of standard input. Returns NULL at end of input. */
static char *read_line_fd(int fd) {
    struct strbuf b = { 0, 0, 0 };
    for (;;) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        sb_putc(&b, c);
        if (c == '\n') break;
    }
    if (!b.s) return 0;
    return sb_take(&b);
}

static char *get_line(const char *ps_var, const char *ps_default) {
    const char *ps = var_get(ps_var);
    char *prompt = prompt_expand(ps ? ps : ps_default);
    char *line = le_readline(prompt);
    free(prompt);
    if (!line) return 0;
    size_t n = strlen(line);
    char *withnl = xmalloc(n + 2);
    memcpy(withnl, line, n);
    withnl[n] = '\n';
    withnl[n + 1] = 0;
    free(line);
    return withnl;
}

static char *get_line_plain_prompt(const char *ps_var, const char *ps_default) {
    const char *ps = var_get(ps_var);
    char *prompt = prompt_expand(ps ? ps : ps_default);
    fputs(prompt, stderr);
    fflush(stderr);
    free(prompt);
    return read_line_fd(0);
}

/* The loop for standard input (interactive or not): one command at a time, asking for
 * continuation lines while a command is incomplete. */
static int run_input(int interactive) {
    int editor = interactive && le_init(0);
    struct parser *p = parser_new("", 0, 1);
    int status = 0;
    int need_more = 1, continuing = 0;
    for (;;) {
        if (need_more) {
            if (interactive && !continuing) {
                jobs_reap(1);
                run_pending_traps();
            }
            sh.interrupted = 0;
            char *line;
            if (editor) line = get_line(continuing ? "PS2" : "PS1", continuing ? "> " : "\\$ ");
            else if (interactive) line = get_line_plain_prompt(continuing ? "PS2" : "PS1", continuing ? "> " : "\\$ ");
            else line = read_line_fd(0);
            if (interactive && le_interrupted) {
                /* Ctrl+C: drop the partial command */
                free(line);
                parser_free(p);
                p = parser_new("", 0, 1);
                continuing = 0;
                sh.status = 130;
                continue;
            }
            if (!line) {
                if (continuing) {
                    fprintf(stderr, "sh: syntax error: unexpected end of file\n");
                    status = 2;
                }
                break;
            }
            if (sh.verbose) fputs(line, stderr);
            parser_append(p, line);
            free(line);
        }
        struct node *n;
        enum parse_result r = parse_command(p, &n);
        if (r == P_INCOMPLETE) {
            parser_rewind(p);
            need_more = 1;
            continuing = 1;
            continue;
        }
        if (r == P_EOF) {
            /* everything parsed: start a fresh buffer so it does not grow forever */
            parser_free(p);
            p = parser_new("", 0, 1);
            need_more = 1;
            continuing = 0;
            continue;
        }
        need_more = 0;
        continuing = 0;
        if (interactive && (r == P_OK || r == P_ERROR)) {
            /* history: the command's text, newlines turned into spaces */
            char text[4096];
            parser_command_text(p, text, sizeof text);
            hist_add(text);
        }
        if (r == P_EMPTY) continue;
        if (r == P_ERROR) {
            sh.status = 2;
            status = 2;
            if (!interactive) break;
            continue;
        }
        sh.lineno = n->lineno;
        status = run_tree(n);
        node_free(n);
        sh.returning = 0;
        fflush(stdout);
    }
    parser_free(p);
    return interactive ? sh.status : status;
}

/* ---- start-up ----------------------------------------------------------------------------- */
static void init_vars(char **envp) {
    var_import_env(envp);
    if (!var_get("PATH")) var_set("PATH", "/bin:/usr/bin:/sbin", V_EXPORT);
    if (!var_get("PS2")) var_set("PS2", "> ", 0);
    if (!var_get("PS4")) var_set("PS4", "+ ", 0);
    if (!var_get("HOME")) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) var_set("HOME", pw->pw_dir, V_EXPORT);
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd)) var_set("PWD", cwd, V_EXPORT);
    var_set_int("PPID", getppid());
    var_set("OPTIND", "1", 0);
    const char *lvl = var_get("SHLVL");
    var_set_int("SHLVL", lvl ? atol(lvl) + 1 : 1);
    var_set_flags("SHLVL", V_EXPORT);
}

static void setup_interactive(void) {
    sh.tty_fd = fcntl(0, F_DUPFD_CLOEXEC, 10);
    if (sh.tty_fd < 0) sh.tty_fd = -1;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;      /* no SA_RESTART: a blocking "wait" or "read" stops */
    sigaction(SIGINT, &sa, 0);
    signal(SIGQUIT, SIG_IGN);
    /* Job control: wait until we own the terminal, then put ourselves in our own
     * process group and make it the terminal's foreground group. */
    if (sh.tty_fd >= 0) {
        pid_t tpg = tcgetpgrp(sh.tty_fd);
        if (tpg >= 0) {
            for (int tries = 0; tries < 100 && (tpg = tcgetpgrp(sh.tty_fd)) != getpgrp(); tries++)
                kill(-getpgrp(), SIGTTIN);
            signal(SIGTSTP, SIG_IGN);
            signal(SIGTTIN, SIG_IGN);
            signal(SIGTTOU, SIG_IGN);
            if (getpgrp() != getpid()) setpgid(0, 0);
            sh.pgid = getpgrp();
            if (tcsetpgrp(sh.tty_fd, sh.pgid) == 0) sh.monitor = 1;
        }
    }
    hist_load();
}

static void usage_exit(void) {
    fprintf(stderr, "usage: sh [-eilnsuvx] [-c COMMANDS [NAME [ARG...]] | FILE [ARG...]]\n");
    exit(2);
}

/* A login shell runs /etc/profile, then $HOME/.profile, whichever exist (before the script
 * file, or the first command of an interactive session). */
static void run_login_profiles(void) {
    source_file("/etc/profile", 1);
    const char *home = var_get("HOME");
    if (home) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/.profile", strcmp(home, "/") ? home : "");
        source_file(p, 1);
    }
}

int main(int argc, char **argv, char **envp) {
    sh.pid = getpid();
    sh.pgid = getpgrp();
    sh.tty_fd = -1;
    sh.arg0 = argv[0] ? argv[0] : "sh";
    init_vars(envp);
    int cmd_mode = 0, force_i = 0, read_stdin = 0;
    if (argv[0] && argv[0][0] == '-') sh.login = 1;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) { i++; break; }
        if (!strcmp(a, "--login")) { sh.login = 1; continue; }
        if (!strcmp(a, "--help")) {
            printf("usage: sh [-eilnsuvx] [-c COMMANDS [NAME [ARG...]] | FILE [ARG...]]\n"
                   "The kern36 shell. In the shell, `help' lists builtin commands.\n");
            return 0;
        }
        if (!strcmp(a, "--version")) { printf("kern36 sh 0.3\n"); return 0; }
        if ((a[0] != '-' && a[0] != '+') || !a[1]) break;
        int on = a[0] == '-';
        for (const char *o = a + 1; *o; o++) {
            switch (*o) {
            case 'c': cmd_mode = 1; break;
            case 'i': force_i = 1; break;
            case 'l': sh.login = 1; break;
            case 's': read_stdin = 1; break;
            case 'o':
                if (i + 1 >= argc || set_option(0, argv[++i], on) < 0) usage_exit();
                break;
            default:
                if (set_option(*o, 0, on) < 0) {
                    fprintf(stderr, "sh: -%c: invalid option\n", *o);
                    usage_exit();
                }
            }
        }
    }
    int status = 0;
    if (cmd_mode) {
        if (i >= argc) { fprintf(stderr, "sh: -c: option requires an argument\n"); return 2; }
        const char *cmd = argv[i++];
        if (i < argc) sh.arg0 = argv[i++];
        pos_set(argc - i, argv + i);
        if (force_i) { sh.interactive = 1; setup_interactive(); }
        status = parse_and_run_string(cmd, 0);
        sh_exit(status);
    }
    if (i < argc && !read_stdin) {
        /* a script file */
        sh.arg0 = argv[i];
        pos_set(argc - i - 1, argv + i + 1);
        struct stat st;
        if (stat(argv[i], &st) == 0 && S_ISDIR(st.st_mode)) {
            fprintf(stderr, "sh: %s: Is a directory\n", argv[i]);
            return 126;
        }
        if (access(argv[i], R_OK) < 0) {
            fprintf(stderr, "sh: %s: %s\n", argv[i], strerror(errno));
            return errno == ENOENT ? 127 : 126;
        }
        if (sh.login) run_login_profiles();
        status = source_file(argv[i], 0);
        sh_exit(status);
    }
    pos_set(argc - i, argv + i);
    sh.interactive = force_i || (isatty(0) && isatty(2));
    if (sh.interactive) {
        setup_interactive();
        if (!var_get("PS1")) var_set("PS1", "\\u@\\h:\\w\\$ ", 0);
    }
    if (sh.login) run_login_profiles();
    if (sh.interactive) {
        const char *env = var_get("ENV");
        if (env && *env) {
            char *e = expand_str(env);
            if (e) { source_file(e, 1); free(e); }
        }
    }
    status = run_input(sh.interactive);
    if (sh.interactive) fputs("exit\n", stderr);
    sh_exit(status);
}
