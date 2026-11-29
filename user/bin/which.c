/* which - show the full path of commands found in $PATH.   which [-a] NAME... */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>

static int found_at(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

int main(int argc, char **argv) {
    int all = 0, i = 1, status = 0;
    if (i < argc && !strcmp(argv[i], "-a")) { all = 1; i++; }
    const char *path = getenv("PATH");
    if (!path) path = "/bin:/usr/bin:/sbin";
    for (; i < argc; i++) {
        int found = 0;
        if (strchr(argv[i], '/')) {
            if (found_at(argv[i])) { puts(argv[i]); found = 1; }
        } else {
            for (const char *p = path;;) {
                const char *e = strchr(p, ':');
                size_t dl = e ? (size_t)(e - p) : strlen(p);
                char full[PATH_MAX];
                snprintf(full, sizeof full, "%.*s%s%s", (int)dl, p, dl ? "/" : "", argv[i]);
                if (found_at(full)) { puts(full); found = 1; if (!all) break; }
                if (!e) break;
                p = e + 1;
            }
        }
        if (!found) status = 1;
    }
    return status;
}
