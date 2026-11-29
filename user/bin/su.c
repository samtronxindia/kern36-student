/* su - run a shell as another user.   su [-] [-c COMMAND] [USER]     (default USER: root)
 *
 * Installed set-user-ID root (mode 4755). Asks for the TARGET user's password (unless the
 * caller is already root), then becomes that user (setgroups, setgid, setuid) and runs
 * the user's shell. With "-" (or -l): a login shell - clean environment, cd to the target's
 * home directory, argv[0] "-sh". Without it the environment is kept, except HOME, SHELL,
 * USER and LOGNAME (and PATH is reset when the target is root). Failures are logged to
 * the kernel log and cost 2 seconds. Compare sudo, which asks for the CALLER's password
 * and checks a policy file. */
#include <crypt.h>
#include <errno.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sha256.h>
#include "acct.h"

static void usage(void) {
    fprintf(stderr, "usage: su [-] [-c COMMAND] [USER]\n");
    exit(2);
}

int main(int argc, char **argv) {
    int login = 0;
    const char *cmd = NULL, *target = "root";
    int have_target = 0;
    for (int i = 1; i < argc; i++) {             /* options may come before or after USER */
        if (!strcmp(argv[i], "-") || !strcmp(argv[i], "-l") || !strcmp(argv[i], "--login")) login = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) cmd = argv[++i];
        else if (argv[i][0] == '-') usage();
        else if (!have_target) { target = argv[i]; have_target = 1; }
        else usage();
    }
    if (geteuid() != 0) {
        fprintf(stderr, "su: must be installed set-user-ID root (chown root /bin/su; chmod 4755 /bin/su)\n");
        return 1;
    }
    uid_t caller = getuid();
    struct passwd *cp = getpwuid(caller);
    char cname[64];
    snprintf(cname, sizeof cname, "%s", cp ? cp->pw_name : "?");
    if (!acct_valid_name(target)) { fprintf(stderr, "su: invalid user name\n"); return 1; }
    struct passwd *pw = getpwnam(target);
    if (!pw) { fprintf(stderr, "su: user %s does not exist\n", target); return 1; }
    if (caller != 0) {
        char pass[256], hash[CRYPT_K36_MAX] = "";
        struct spwd *sp = getspnam(target);
        if (sp && strlen(sp->sp_pwdp) < sizeof hash) strcpy(hash, sp->sp_pwdp);
        if (!getpass_tty("Password: ", pass, sizeof pass)) { explicit_bzero(hash, sizeof hash); return 1; }
        int ok = crypt_verify(pass, hash);
        explicit_bzero(pass, sizeof pass);
        explicit_bzero(hash, sizeof hash);
        if (!ok) {
            acct_log("su: FAILED su from %s (uid %u) to %s\n", cname, (unsigned)caller, target);
            struct timespec t = { 2, 0 };
            while (nanosleep(&t, &t) < 0 && errno == EINTR) {}
            fprintf(stderr, "su: Authentication failure\n");
            return 1;
        }
        pw = getpwnam(target);   /* getspnam may have reused buffers: look up again */
        if (!pw) return 1;
    }
    struct passwd t = *pw;
    char name[64], dir[256], shell[256];
    if (strlen(t.pw_name) >= sizeof name || strlen(t.pw_dir) >= sizeof dir || strlen(t.pw_shell) >= sizeof shell)
        return 1;
    strcpy(name, t.pw_name); strcpy(dir, t.pw_dir); strcpy(shell, t.pw_shell[0] ? t.pw_shell : "/bin/sh");
    t.pw_name = name; t.pw_dir = dir; t.pw_shell = shell;
    acct_log("su: %s (uid %u) became %s\n", cname, (unsigned)caller, name);
    if (acct_become(&t) < 0) { fprintf(stderr, "su: cannot change to %s: %s\n", name, strerror(errno)); return 1; }
    if (login) {
        const char *term = getenv("TERM");
        char tb[64];
        snprintf(tb, sizeof tb, "%s", term && acct_valid_field(term) ? term : "linux");
        if (clearenv() != 0 || setenv("TERM", tb, 1)) return 1;
    }
    if (setenv("HOME", dir, 1) || setenv("SHELL", shell, 1) || setenv("USER", name, 1) ||
        setenv("LOGNAME", name, 1)) return 1;
    if (login || t.pw_uid == 0)
        if (setenv("PATH", t.pw_uid == 0 ? "/sbin:/bin:/usr/bin" : "/bin:/usr/bin:/sbin", 1)) return 1;
    if (login && chdir(dir) < 0) {
        fprintf(stderr, "su: warning: cannot change to %s: %s\n", dir, strerror(errno));
        if (chdir("/") < 0) return 1;
    }
    const char *base = strrchr(shell, '/');
    base = base ? base + 1 : shell;
    char arg0[64];
    snprintf(arg0, sizeof arg0, "%s%s", login ? "-" : "", base);
    char *nargv[4] = { arg0, NULL, NULL, NULL };
    if (cmd) { nargv[1] = "-c"; nargv[2] = (char *)cmd; }
    execv(shell, nargv);
    fprintf(stderr, "su: cannot run %s: %s\n", shell, strerror(errno));
    return 1;
}
