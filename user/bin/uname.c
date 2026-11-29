/* uname - print system information.   uname [-asnrvmo] */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <err.h>
#include <sys/utsname.h>

int main(int argc, char **argv) {
    int s = 0, n = 0, r = 0, v = 0, m = 0, o = 0, c;
    while ((c = getopt(argc, argv, "asnrvmopi")) != -1) {
        switch (c) {
        case 'a': s = n = r = v = m = o = 1; break;
        case 's': s = 1; break;
        case 'n': n = 1; break;
        case 'r': r = 1; break;
        case 'v': v = 1; break;
        case 'm': case 'p': case 'i': m = 1; break;
        case 'o': o = 1; break;
        default: fprintf(stderr, "usage: uname [-asnrvmo]\n"); return 1;
        }
    }
    if (!(s | n | r | v | m | o)) s = 1;
    struct utsname u;
    if (uname(&u) < 0) err(1, "uname");
    const char *os = strcmp(u.sysname, "Linux") ? u.sysname : "GNU/Linux";
    const char *f[] = { s ? u.sysname : 0, n ? u.nodename : 0, r ? u.release : 0, v ? u.version : 0,
                        m ? u.machine : 0, o ? os : 0 };
    int first = 1;
    for (int i = 0; i < 6; i++) if (f[i]) { printf("%s%s", first ? "" : " ", f[i]); first = 0; }
    putchar('\n');
    return 0;
}
