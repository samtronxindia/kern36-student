/* usermod - change a user account (root only).
 *   usermod -aG GROUP[,GROUP...] USER     add USER to these groups (keeps the others)
 *   usermod -G GROUP[,GROUP...] USER      USER's supplementary groups become exactly these
 *   usermod -s SHELL USER                 change the login shell
 * Group changes take effect at the user's next login (or su / sudo), when initgroups runs. */
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "acct.h"

static int usage(void) {
    fprintf(stderr, "usage: usermod [-a] -G GROUP[,GROUP...] USER  |  usermod -s SHELL USER\n");
    return 2;
}

int main(int argc, char **argv) {
    int append = 0, c;
    const char *groups = NULL, *shell = NULL;
    while ((c = getopt(argc, argv, "aG:s:")) != -1) {
        if (c == 'a') append = 1;
        else if (c == 'G') groups = optarg;
        else if (c == 's') shell = optarg;
        else return usage();
    }
    if (optind != argc - 1 || (!groups && !shell) || (append && !groups)) return usage();
    const char *user = argv[optind];
    if (geteuid() != 0) { fprintf(stderr, "usermod: only root may change accounts\n"); return 1; }
    if (!acct_valid_name(user) || !getpwnam(user)) { fprintf(stderr, "usermod: user '%s' does not exist\n", user); return 1; }
    if (groups) {
        char tmp[512];
        snprintf(tmp, sizeof tmp, "%s", groups);
        char *save, *g;
        for (g = strtok_r(tmp, ",", &save); g; g = strtok_r(NULL, ",", &save))
            if (!getgrnam(g)) { fprintf(stderr, "usermod: group '%s' does not exist\n", g); return 1; }
    }
    if (shell && (shell[0] != '/' || !acct_valid_field(shell))) { fprintf(stderr, "usermod: bad shell\n"); return 1; }
    if (acct_lock("usermod") < 0) return 1;
    acct_block_signals(1);
    int r = 0;
    if (groups && acct_group_members(user, groups, append ? ACCT_MEM_ADD : ACCT_MEM_SET) < 0) {
        fprintf(stderr, "usermod: cannot update %s: %s\n", ACCT_GROUP, strerror(errno));
        r = 1;
    }
    if (!r && shell) {
        size_t len;
        char *old = acct_read(ACCT_PASSWD, &len);
        struct sbuf b = { 0 };
        for (char *line = old; old && *line;) {
            char *nl = strchr(line, '\n');
            size_t n = nl ? (size_t)(nl - line) : strlen(line);
            const char *last = NULL;
            if (acct_line_is(line, n, user)) {
                int colons = 0;
                for (size_t k = 0; k < n; k++) if (line[k] == ':' && ++colons == 6) last = line + k;
            }
            if (last) { sb_add(&b, line, (size_t)(last - line) + 1); sb_str(&b, shell); }
            else sb_add(&b, line, n);
            sb_str(&b, "\n");
            line += n + (nl ? 1 : 0);
        }
        if (!old || b.oom || acct_replace(ACCT_PASSWD, b.s, b.n, 0644, 0, 0) < 0) {
            fprintf(stderr, "usermod: cannot update %s\n", ACCT_PASSWD);
            r = 1;
        }
        free(old);
        free(b.s);
    }
    acct_unlock();
    acct_block_signals(0);
    if (!r) acct_log("usermod: changed %s%s%s%s%s\n", user, groups ? " groups " : "", groups ? groups : "",
                     shell ? " shell " : "", shell ? shell : "");
    return r;
}
