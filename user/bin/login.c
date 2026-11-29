/* login - sign on at the console.   login [-f USER] [USER]
 *
 * Started by init (as root) on the console, per /etc/inittab. Step by step:
 *   1. ask for a user name ("kern36 (tty2) login: ": the host name and the terminal) and a
 *      password (echo off);
 *   2. look the user up in /etc/passwd and the password hash in /etc/shadow, and check the
 *      password (crypt_verify: PBKDF2-HMAC-SHA256, constant-time compare). An unknown user
 *      costs the same time as a wrong password, so timing does not reveal valid names;
 *   3. on failure: wait 2 seconds, "Login incorrect", log it to the kernel log; after 3
 *      failures exit (init starts a fresh login);
 *   4. on success: become the user - setgroups (initgroups), setgid, setuid, in that order,
 *      because each step needs the privilege the next one gives up - and verify that the
 *      ids really changed and root cannot be regained;
 *   5. a clean environment (HOME, USER, LOGNAME, SHELL, PATH, TERM), cd to the home
 *      directory, and exec the user's shell as a login shell (argv[0] = "-sh").
 * -f USER skips the password ("already authenticated"): only root may use it; this is the
 * autologin of /etc/inittab ("console:respawn:/bin/login -f root"). */
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sha256.h>
#include "acct.h"

#define TRIES 3

/* A real-looking hash to verify against when the user does not exist (same cost). */
static const char *const dummy_hash =
    "$k36$20000$00000000000000000000000000000000$0000000000000000000000000000000000000000000000000000000000000000";

static void host(char *buf, size_t cap) {
    int fd = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? read(fd, buf, cap - 1) : -1;
    if (fd >= 0) close(fd);
    if (n > 0) { buf[n] = 0; buf[strcspn(buf, "\n")] = 0; }
    if (n <= 0 || !buf[0]) {
        struct utsname u;
        snprintf(buf, cap, "%s", uname(&u) == 0 ? u.nodename : "kern36");
    }
}

/* Read the user name with echo on. NULL on end of file. */
static char *read_name(const char *prompt, char *buf, size_t cap) {
    fputs(prompt, stdout);
    fflush(stdout);
    if (!fgets(buf, (int)cap, stdin)) return NULL;
    if (!strchr(buf, '\n')) {                       /* too long: drain the line, reject */
        int c;
        while ((c = getchar()) != EOF && c != '\n') {}
        buf[0] = 0;
        return buf;
    }
    buf[strcspn(buf, "\r\n")] = 0;
    return buf;
}

/* Check name + password. Returns the passwd entry (static) or NULL. */
static struct passwd *authenticate(const char *name, const char *pass) {
    struct passwd *pw = acct_valid_name(name) ? getpwnam(name) : NULL;
    char hash[CRYPT_K36_MAX] = "";
    if (pw) {
        struct spwd *sp = getspnam(name);
        if (sp && strlen(sp->sp_pwdp) < sizeof hash) strcpy(hash, sp->sp_pwdp);
    }
    int ok = crypt_verify(pass, pw && hash[0] ? hash : dummy_hash);
    explicit_bzero(hash, sizeof hash);
    return ok && pw ? getpwnam(name) : NULL;   /* refetch: getspnam may share buffers */
}

static void nap(int s) {
    struct timespec t = { s, 0 };
    while (nanosleep(&t, &t) < 0 && errno == EINTR) {}
}

static void start_session(const struct passwd *pw0) {
    struct passwd pw = *pw0;
    char name[64], dir[256], shell[256];
    if (strlen(pw.pw_name) >= sizeof name || strlen(pw.pw_dir) >= sizeof dir ||
        strlen(pw.pw_shell) >= sizeof shell) {
        fprintf(stderr, "login: bad /etc/passwd entry\n");
        exit(1);
    }
    strcpy(name, pw.pw_name); strcpy(dir, pw.pw_dir); strcpy(shell, pw.pw_shell[0] ? pw.pw_shell : "/bin/sh");
    pw.pw_name = name; pw.pw_dir = dir; pw.pw_shell = shell;
    if (acct_become(&pw) < 0) {
        fprintf(stderr, "login: cannot change to user %s: %s\n", name, strerror(errno));
        exit(1);
    }
    const char *term = getenv("TERM");
    char tbuf[64];
    snprintf(tbuf, sizeof tbuf, "%s", term && acct_valid_field(term) ? term : "linux");
    /* A fresh environment: nothing from whoever started login leaks into the session. */
    if (clearenv() != 0) exit(1);
    if (setenv("HOME", dir, 1) || setenv("USER", name, 1) || setenv("LOGNAME", name, 1) ||
        setenv("SHELL", shell, 1) || setenv("TERM", tbuf, 1) ||
        setenv("PATH", pw.pw_uid == 0 ? "/sbin:/bin:/usr/bin" : "/bin:/usr/bin:/sbin", 1)) exit(1);
    if (chdir(dir) < 0) {
        printf("login: no home directory %s; starting in /\n", dir);
        if (chdir("/") < 0) exit(1);
        setenv("HOME", "/", 1);
    }
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    const char *base = strrchr(shell, '/');
    char arg0[64];
    snprintf(arg0, sizeof arg0, "-%s", base ? base + 1 : shell);
    char *argv[] = { arg0, NULL };
    execv(shell, argv);
    fprintf(stderr, "login: cannot run %s: %s\n", shell, strerror(errno));
    exit(1);
}

int main(int argc, char **argv) {
    const char *preauth = NULL, *given = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f") && i + 1 < argc) preauth = argv[++i];
        else if (argv[i][0] == '-') { fprintf(stderr, "usage: login [-f USER] [USER]\n"); return 2; }
        else given = argv[i];
    }
    if (geteuid() != 0) {
        fprintf(stderr, "login: must be run as root (it is started by init on the console)\n");
        return 1;
    }
    /* Ctrl+C at the prompt must not leave a half-set-up login: just start over. */
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    if (preauth) {
        if (getuid() != 0) { fprintf(stderr, "login: -f is for root only\n"); return 1; }
        struct passwd *pw = getpwnam(preauth);
        if (!pw) { fprintf(stderr, "login: no user %s\n", preauth); return 1; }
        start_session(pw);
    }
    char hostname[64], prompt[96], name[64], pass[256];
    host(hostname, sizeof hostname);
    /* Name the terminal in the prompt, so it is clear which virtual console this is. */
    const char *tn = ttyname(0), *tbase = tn ? strrchr(tn, '/') : NULL;
    char where[48] = "the console";
    if (tbase && tbase[1]) {
        snprintf(prompt, sizeof prompt, "%s (%s) login: ", hostname, tbase + 1);
        snprintf(where, sizeof where, "%s", tn);
    } else {
        snprintf(prompt, sizeof prompt, "%s login: ", hostname);
    }
    for (int t = 0; t < TRIES; t++) {
        if (given && t == 0) snprintf(name, sizeof name, "%s", given);
        else {
            if (t == 0) printf("\n");
            if (!read_name(prompt, name, sizeof name)) return 1;
            if (!name[0]) { t--; continue; }          /* empty line: ask again, no penalty */
        }
        if (!getpass_tty("Password: ", pass, sizeof pass)) return 1;
        struct passwd *pw = authenticate(name, pass);
        explicit_bzero(pass, sizeof pass);
        if (pw) start_session(pw);
        acct_log("login: FAILED LOGIN for '%.32s' on %s\n", acct_valid_name(name) ? name : "(invalid name)", where);
        nap(2);
        printf("Login incorrect\n");
    }
    nap(1);
    return 1;
}
