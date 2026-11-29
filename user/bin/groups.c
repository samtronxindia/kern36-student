/* groups - print the groups a user is in.   groups [USER...]
 * Without USER: the groups of the running process (effective group + supplementary). */
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <unistd.h>
#include "util.h"

static void print(const gid_t *l, int n) {
    for (int i = 0; i < n; i++) printf("%s%s", i ? " " : "", group_name(l[i]));
    putchar('\n');
}

int main(int argc, char **argv) {
    gid_t list[32];
    int rc = 0;
    if (argc < 2) {
        gid_t sup[32];
        int ns = getgroups(32, sup), n = 0;
        if (ns < 0) ns = 0;
        list[n++] = getegid();
        for (int i = 0; i < ns; i++) {
            int dup = 0;
            for (int k = 0; k < n; k++) if (list[k] == sup[i]) dup = 1;
            if (!dup) list[n++] = sup[i];
        }
        print(list, n);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        struct passwd *pw = getpwnam(argv[i]);
        if (!pw) { fprintf(stderr, "groups: '%s': no such user\n", argv[i]); rc = 1; continue; }
        char name[64];
        snprintf(name, sizeof name, "%s", pw->pw_name);
        int n = 32;
        if (getgrouplist(name, pw->pw_gid, list, &n) < 0) n = 32;
        printf("%s : ", name);
        print(list, n);
    }
    return rc;
}
