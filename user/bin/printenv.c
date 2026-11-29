/* printenv - print environment variables.   printenv [NAME...] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc == 1) {
        for (char **e = environ; e && *e; e++) puts(*e);
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        const char *v = getenv(argv[i]);
        if (v) puts(v);
        else status = 1;
    }
    return status;
}
