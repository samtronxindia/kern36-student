/* passwd - change a password.   passwd [USER]      passwd -l|-u USER   (lock / unlock)
 *
 * Installed set-user-ID root: /etc/shadow is readable and writable by root only. A normal
 * user may change only their own password and must type the current one first; root may
 * set anyone's without it, and lock (-l: prefix the hash with '!') or unlock (-u) accounts.
 * The new password is typed twice (echo off); for normal users it must be 6+ characters and
 * differ from the user name. The new hash ($k36$, fresh random salt; see <crypt.h>) is
 * written with the safe update of acct.h: lock file, complete new file, fsync, rename. */
#include <crypt.h>
#include <errno.h>
#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sha256.h>
#include "acct.h"

static void die(const char *msg) {
    fprintf(stderr, "passwd: %s\n", msg);
    acct_unlock();
    exit(1);
}

/* Rewrite /etc/shadow with user's hash field replaced by hash (NULL: lock/unlock with op). */
static void update_shadow(const char *user, const char *hash, int op) {
    if (acct_lock("passwd") < 0) exit(1);
    acct_block_signals(1);
    size_t len;
    char *old = acct_read(ACCT_SHADOW, &len);
    if (!old) die("cannot read /etc/shadow");
    struct sbuf nb = { 0 };
    int found = 0;
    long today = (long)(time(NULL) / 86400);
    for (char *line = old; *line;) {
        char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (!found && acct_line_is(line, n, user)) {
            found = 1;
            const char *f2 = line + strlen(user) + 1;           /* the hash field */
            const char *rest = memchr(f2, ':', n - (size_t)(f2 - line));
            size_t hl = rest ? (size_t)(rest - f2) : n - (size_t)(f2 - line);
            sb_str(&nb, user);
            sb_str(&nb, ":");
            if (hash) sb_str(&nb, hash);
            else if (op == 'l') { if (hl == 0 || f2[0] != '!') sb_str(&nb, "!"); sb_add(&nb, f2, hl); }
            else { if (hl && f2[0] == '!') sb_add(&nb, f2 + 1, hl - 1); else sb_add(&nb, f2, hl); }
            if (hash) {
                /* field 3 = day of the last change; keep the remaining fields */
                const char *r3 = rest ? memchr(rest + 1, ':', n - (size_t)(rest + 1 - line)) : NULL;
                sb_fmt(&nb, ":%ld", today);
                if (r3) sb_add(&nb, r3, n - (size_t)(r3 - line));
                else sb_str(&nb, ":0:99999:7:::");
            } else if (rest) {
                sb_add(&nb, rest, n - (size_t)(rest - line));
            }
            sb_str(&nb, "\n");
        } else {
            sb_add(&nb, line, n);
            sb_str(&nb, "\n");
        }
        line += n + (nl ? 1 : 0);
    }
    if (!found) {                                   /* user in passwd but not in shadow: add */
        if (!hash) die("user has no entry in /etc/shadow");
        sb_fmt(&nb, "%s:%s:%ld:0:99999:7:::\n", user, hash, today);
    }
    if (nb.oom) die("out of memory");
    if (acct_replace(ACCT_SHADOW, nb.s, nb.n, 0600, 0, 0) < 0) {
        fprintf(stderr, "passwd: cannot write /etc/shadow: %s\n", strerror(errno));
        acct_unlock();
        exit(1);
    }
    explicit_bzero(nb.s, nb.cap);
    explicit_bzero(old, len);
    acct_unlock();
    acct_block_signals(0);
}

int main(int argc, char **argv) {
    int op = 0;
    int i = 1;
    if (i < argc && (!strcmp(argv[i], "-l") || !strcmp(argv[i], "-u"))) op = argv[i++][1];
    if (argc - i > 1 || (op && argc - i != 1)) {
        fprintf(stderr, "usage: passwd [USER]  |  passwd -l USER  |  passwd -u USER\n");
        return 2;
    }
    if (geteuid() != 0) die("must be installed set-user-ID root (chmod 4755 /bin/passwd)");
    uid_t caller = getuid();
    struct passwd *cp = getpwuid(caller);
    if (!cp) die("you do not exist in /etc/passwd");
    char user[64];
    snprintf(user, sizeof user, "%s", i < argc ? argv[i] : cp->pw_name);
    if (!acct_valid_name(user)) die("invalid user name");
    struct passwd *pw = getpwnam(user);
    if (!pw) die("no such user");
    if (caller != 0 && pw->pw_uid != caller) die("you may not change the password of another user");
    if (op) {
        if (caller != 0) die("only root may lock or unlock accounts");
        update_shadow(user, NULL, op);
        acct_log("passwd: %s %s by root\n", user, op == 'l' ? "locked" : "unlocked");
        printf("passwd: password for %s %s\n", user, op == 'l' ? "locked" : "unlocked");
        return 0;
    }
    printf("Changing password for %s.\n", user);
    char p0[256], p1[256], p2[256], hash[CRYPT_K36_MAX];
    if (caller != 0) {
        struct spwd *sp = getspnam(user);
        char cur[CRYPT_K36_MAX] = "";
        if (sp && strlen(sp->sp_pwdp) < sizeof cur) strcpy(cur, sp->sp_pwdp);
        if (!getpass_tty("Current password: ", p0, sizeof p0)) return 1;
        int ok = crypt_verify(p0, cur);
        explicit_bzero(p0, sizeof p0);
        explicit_bzero(cur, sizeof cur);
        if (!ok) {
            acct_log("passwd: FAILED password change for %s (wrong current password)\n", user);
            struct timespec t = { 2, 0 };
            while (nanosleep(&t, &t) < 0 && errno == EINTR) {}
            die("Authentication token manipulation error (wrong password)");
        }
    }
    if (!getpass_tty("New password: ", p1, sizeof p1)) return 1;
    if (!getpass_tty("Retype new password: ", p2, sizeof p2)) { explicit_bzero(p1, sizeof p1); return 1; }
    int same = !strcmp(p1, p2);
    explicit_bzero(p2, sizeof p2);
    if (!same) { explicit_bzero(p1, sizeof p1); die("Sorry, passwords do not match"); }
    if (!p1[0]) { die("empty password; nothing changed (use passwd -l to lock an account)"); }
    if (caller != 0 && (strlen(p1) < 6 || !strcmp(p1, user))) {
        explicit_bzero(p1, sizeof p1);
        die("password too weak: at least 6 characters, not the user name");
    }
    if (crypt_make(p1, hash, sizeof hash) < 0) { explicit_bzero(p1, sizeof p1); die("cannot hash the password"); }
    explicit_bzero(p1, sizeof p1);
    update_shadow(user, hash, 0);
    explicit_bzero(hash, sizeof hash);
    acct_log("passwd: password of %s changed by uid %u\n", user, (unsigned)caller);
    printf("passwd: password updated successfully\n");
    return 0;
}
