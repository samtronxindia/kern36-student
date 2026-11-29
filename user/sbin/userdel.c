/* userdel - delete a user account (root only).   userdel [-r] USER
 * Removes USER from /etc/passwd, /etc/shadow and every group's member list, and deletes the
 * user's private group (same name, no other members). -r also removes the home directory
 * if it is below /home. root cannot be deleted. Running processes of the user are not
 * killed (use kill first). */
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include "acct.h"

int main(int argc, char **argv) {
    int rmhome = 0, c;
    while ((c = getopt(argc, argv, "r")) != -1) {
        if (c == 'r') rmhome = 1;
        else { fprintf(stderr, "usage: userdel [-r] USER\n"); return 2; }
    }
    if (optind != argc - 1) { fprintf(stderr, "usage: userdel [-r] USER\n"); return 2; }
    const char *user = argv[optind];
    if (geteuid() != 0) { fprintf(stderr, "userdel: only root may delete users\n"); return 1; }
    struct passwd *pw = acct_valid_name(user) ? getpwnam(user) : NULL;
    if (!pw) { fprintf(stderr, "userdel: user '%s' does not exist\n", user); return 1; }
    if (pw->pw_uid == 0) { fprintf(stderr, "userdel: refusing to delete a uid 0 account\n"); return 1; }
    char home[256];
    snprintf(home, sizeof home, "%s", pw->pw_dir);
    gid_t gid = pw->pw_gid;
    if (acct_lock("userdel") < 0) return 1;
    acct_block_signals(1);
    int r = 0;
    if (acct_remove_line(ACCT_PASSWD, user, 0644) < 0 || acct_remove_line(ACCT_SHADOW, user, 0600) < 0 ||
        acct_group_members(user, NULL, ACCT_MEM_DEL) < 0) {
        fprintf(stderr, "userdel: cannot update the account files: %s\n", strerror(errno));
        r = 1;
    }
    struct group *g = getgrnam(user);
    if (!r && g && g->gr_gid == gid && !g->gr_mem[0] && acct_remove_line(ACCT_GROUP, user, 0644) < 0) r = 1;
    acct_unlock();
    acct_block_signals(0);
    if (!r && rmhome) {
        /* only a plain directory below /home, never "/" or "/home" itself */
        if (strncmp(home, "/home/", 6) || strstr(home, "/..") || !home[6]) {
            fprintf(stderr, "userdel: not removing home directory %s (not below /home)\n", home);
        } else {
            pid_t p = fork();
            if (p == 0) { execl("/bin/rm", "rm", "-rf", "--", home, (char *)NULL); _exit(127); }
            int st;
            if (p < 0 || waitpid(p, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st)) {
                fprintf(stderr, "userdel: could not remove %s\n", home);
                r = 1;
            }
        }
    }
    if (!r) acct_log("userdel: deleted user %s\n", user);
    return r;
}
