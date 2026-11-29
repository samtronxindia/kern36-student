/* useradd - create a user account (root only).
 *   useradd [-u UID] [-g GROUP] [-G GROUP,...] [-d HOME] [-s SHELL] [-c COMMENT] [-m] NAME
 * Adds NAME to /etc/passwd and /etc/shadow (password locked: "!" - set one with passwd).
 * Without -g a private group NAME with the same id is created in /etc/group. -G adds the
 * user to existing groups. -m creates the home directory (mode 0750, owned by the user).
 * New uids start at 1000. All files are changed with the safe update of acct.h. */
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "acct.h"

static void die(const char *fmt, const char *a) {
    fprintf(stderr, "useradd: ");
    fprintf(stderr, fmt, a);
    fprintf(stderr, "\n");
    acct_unlock();
    exit(1);
}

/* Append line to path (rewrite + rename). */
static void append(const char *path, const char *line, mode_t mode) {
    size_t len;
    char *old = acct_read(path, &len);
    if (!old) die("cannot read %s", path);
    struct sbuf b = { 0 };
    sb_add(&b, old, len);
    if (len && old[len - 1] != '\n') sb_str(&b, "\n");
    sb_str(&b, line);
    if (b.oom || acct_replace(path, b.s, b.n, mode, 0, 0) < 0) die("cannot write %s", path);
    free(old);
    free(b.s);
}

int main(int argc, char **argv) {
    const char *uids = NULL, *grp = NULL, *groups = NULL, *home = NULL, *shell = "/bin/sh", *comment = "";
    int mkhome = 0, c;
    while ((c = getopt(argc, argv, "u:g:G:d:s:c:m")) != -1) {
        switch (c) {
        case 'u': uids = optarg; break;
        case 'g': grp = optarg; break;
        case 'G': groups = optarg; break;
        case 'd': home = optarg; break;
        case 's': shell = optarg; break;
        case 'c': comment = optarg; break;
        case 'm': mkhome = 1; break;
        default:
            fprintf(stderr, "usage: useradd [-u UID] [-g GROUP] [-G GROUP,...] [-d HOME] [-s SHELL] [-c COMMENT] [-m] NAME\n");
            return 2;
        }
    }
    if (optind != argc - 1) { fprintf(stderr, "useradd: exactly one user name\n"); return 2; }
    const char *name = argv[optind];
    if (geteuid() != 0) die("%s", "only root may add users");
    if (!acct_valid_name(name)) die("invalid user name '%s' (use a-z 0-9 _ -, at most 32)", name);
    char hb[300];
    if (!home) { snprintf(hb, sizeof hb, "/home/%s", name); home = hb; }
    if (home[0] != '/' || !acct_valid_field(home) || !acct_valid_field(shell) || !acct_valid_field(comment) ||
        strchr(comment, ','))
        die("%s", "home, shell and comment must not contain ':' , ',' or control characters");
    if (groups) {
        char tmp[512];
        snprintf(tmp, sizeof tmp, "%s", groups);
        char *save, *g;
        for (g = strtok_r(tmp, ",", &save); g; g = strtok_r(NULL, ",", &save))
            if (!getgrnam(g)) die("group '%s' does not exist", g);
    }
    if (acct_lock("useradd") < 0) return 1;
    acct_block_signals(1);
    if (getpwnam(name)) die("user '%s' already exists", name);
    uid_t uid;
    if (uids) {
        if (acct_user_id(uids, &uid) < 0 || getpwnam(uids)) die("bad uid '%s'", uids);
        if (getpwuid(uid)) die("uid %s is in use", uids);
    } else {
        uid = 1000;
        struct passwd *p;
        setpwent();
        while ((p = getpwent())) if (p->pw_uid >= uid && p->pw_uid < 60000) uid = p->pw_uid + 1;
        endpwent();
        while (getgrgid(uid) && !grp) uid++;      /* keep uid == private gid */
    }
    gid_t gid;
    if (grp) {
        struct group *g = getgrnam(grp);
        if (g) gid = g->gr_gid;
        else if (acct_group_id(grp, &gid) < 0 || !getgrgid(gid)) die("group '%s' does not exist", grp);
    } else {
        if (getgrnam(name)) die("a group named '%s' exists; use -g", name);
        gid = uid;
        char line[256];
        snprintf(line, sizeof line, "%s:x:%u:\n", name, (unsigned)gid);
        append(ACCT_GROUP, line, 0644);
    }
    char line[1024];
    snprintf(line, sizeof line, "%s:x:%u:%u:%s:%s:%s\n", name, (unsigned)uid, (unsigned)gid, comment, home, shell);
    append(ACCT_PASSWD, line, 0644);
    snprintf(line, sizeof line, "%s:!:%ld:0:99999:7:::\n", name, (long)(time(NULL) / 86400));
    append(ACCT_SHADOW, line, 0600);
    if (groups && acct_group_members(name, groups, ACCT_MEM_ADD) < 0) die("cannot write %s", ACCT_GROUP);
    acct_unlock();
    acct_block_signals(0);
    if (mkhome) {
        if (mkdir(home, 0750) < 0 && errno != EEXIST) die("cannot create %s", home);
        if (chown(home, uid, gid) < 0 || chmod(home, 0750) < 0) die("cannot set the owner of %s", home);
    }
    acct_log("useradd: new user %s uid %u gid %u\n", name, (unsigned)uid, (unsigned)gid);
    return 0;
}
