/* pwd - print the current working directory.   pwd [-L | -P] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <err.h>
#include <sys/stat.h>

int main(int argc, char **argv) {
    int logical = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-L")) logical = 1;
        else if (!strcmp(argv[i], "-P")) logical = 0;
        else { fprintf(stderr, "usage: pwd [-L | -P]\n"); return 1; }
    }
    char buf[PATH_MAX];
    if (!getcwd(buf, sizeof buf)) err(1, "getcwd");
    const char *pwd = getenv("PWD");
    struct stat a, b;
    /* -L: use $PWD if it names the same directory (it may contain symbolic links) */
    if (logical && pwd && pwd[0] == '/' && stat(pwd, &a) == 0 && stat(".", &b) == 0 &&
        a.st_dev == b.st_dev && a.st_ino == b.st_ino) puts(pwd);
    else puts(buf);
    return 0;
}
