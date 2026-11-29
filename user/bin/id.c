/* id - print user and group ids.   id [-u | -g | -G] [-n] [-r] [USER]
 *   id            uid=1000(student) gid=1000(student) [euid=0(root)] groups=1000(student),10(wheel)
 *   -u / -g       effective user / group id (-r: the real one); -G all group ids; -n names.
 * With USER, the ids come from /etc/passwd and /etc/group instead of the running process. */
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "util.h"

static void one(unsigned id, const char *name, int n) {
    if (n) fputs(name, stdout); else printf("%u", id);
}

int main(int argc, char **argv) {
    int c, u = 0, g = 0, G = 0, n = 0, r = 0;
    while ((c = getopt(argc, argv, "ugGnr")) != -1) {
        if (c == 'u') u = 1;
        else if (c == 'g') g = 1;
        else if (c == 'G') G = 1;
        else if (c == 'n') n = 1;
        else if (c == 'r') r = 1;
        else { fprintf(stderr, "usage: id [-u|-g|-G] [-n] [-r] [USER]\n"); return 1; }
    }
    if (u + g + G > 1) { fprintf(stderr, "id: cannot print \"only\" of more than one choice\n"); return 1; }
    uid_t ruid, euid;
    gid_t rgid, egid, list[32];
    int ng;
    if (optind < argc) {
        struct passwd *pw = getpwnam(argv[optind]);
        if (!pw) { fprintf(stderr, "id: '%s': no such user\n", argv[optind]); return 1; }
        ruid = euid = pw->pw_uid;
        rgid = egid = pw->pw_gid;
        char name[64];
        snprintf(name, sizeof name, "%s", pw->pw_name);
        ng = 32;
        if (getgrouplist(name, rgid, list, &ng) < 0) ng = 32;
    } else {
        ruid = getuid(); euid = geteuid(); rgid = getgid(); egid = getegid();
        gid_t sup[32];
        int ns = getgroups(32, sup);
        if (ns < 0) ns = 0;
        ng = 0;
        list[ng++] = egid;
        for (int i = 0; i < ns; i++) {
            int dup = 0;
            for (int k = 0; k < ng; k++) if (list[k] == sup[i]) dup = 1;
            if (!dup && ng < 32) list[ng++] = sup[i];
        }
    }
    if (u) { uid_t x = r ? ruid : euid; one(x, user_name(x), n); putchar('\n'); return 0; }
    if (g) { gid_t x = r ? rgid : egid; one(x, group_name(x), n); putchar('\n'); return 0; }
    if (G) {
        for (int i = 0; i < ng; i++) { if (i) putchar(' '); one(list[i], group_name(list[i]), n); }
        putchar('\n');
        return 0;
    }
    printf("uid=%u(%s) ", ruid, user_name(ruid));
    printf("gid=%u(%s) ", rgid, group_name(rgid));
    if (euid != ruid) printf("euid=%u(%s) ", euid, user_name(euid));
    if (egid != rgid) printf("egid=%u(%s) ", egid, group_name(egid));
    printf("groups=");
    for (int i = 0; i < ng; i++) printf("%s%u(%s)", i ? "," : "", list[i], group_name(list[i]));
    putchar('\n');
    return 0;
}
