/* env - run a program in a modified environment, or print the environment.
 *   env [-i] [-u NAME]... [NAME=VALUE]... [COMMAND [ARG...]] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <err.h>

int main(int argc, char **argv) {
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-i") || !strcmp(argv[i], "-")) clearenv();
        else if (!strcmp(argv[i], "-u") && i + 1 < argc) unsetenv(argv[++i]);
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else { fprintf(stderr, "usage: env [-i] [-u NAME] [NAME=VALUE]... [COMMAND [ARG...]]\n"); return 125; }
    }
    for (; i < argc && strchr(argv[i], '='); i++)
        if (putenv(argv[i]) < 0) err(125, "cannot set '%s'", argv[i]);
    if (i >= argc) {
        for (char **e = environ; e && *e; e++) puts(*e);
        return 0;
    }
    execvp(argv[i], argv + i);
    int e = errno;
    warn("'%s'", argv[i]);
    return e == ENOENT ? 127 : 126;
}
