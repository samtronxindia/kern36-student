/* dirname - strip the last component of each NAME.   dirname NAME... */
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "dirname: missing operand\n"); return 1; }
    for (int i = 1; i < argc; i++) {
        const char *p = argv[i];
        size_t n = strlen(p);
        while (n > 1 && p[n - 1] == '/') n--;
        while (n > 0 && p[n - 1] != '/') n--;
        if (n == 0) { puts("."); continue; }
        while (n > 1 && p[n - 1] == '/') n--;
        printf("%.*s\n", (int)n, p);
    }
    return 0;
}
