/* basename - strip directory and suffix.   basename NAME [SUFFIX]   basename -a NAME... */
#include <stdio.h>
#include <string.h>

static void show(const char *name, const char *suffix) {
    size_t n = strlen(name);
    while (n > 1 && name[n - 1] == '/') n--;
    size_t s = n;
    while (s > 0 && name[s - 1] != '/') s--;
    if (n == 1 && name[0] == '/') { puts("/"); return; }
    size_t len = n - s;
    if (suffix) {
        size_t sl = strlen(suffix);
        if (sl < len && !memcmp(name + n - sl, suffix, sl)) len -= sl;
    }
    printf("%.*s\n", (int)len, name + s);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "basename: missing operand\n"); return 1; }
    if (!strcmp(argv[1], "-a")) { for (int i = 2; i < argc; i++) show(argv[i], 0); return 0; }
    if (argc > 3) { fprintf(stderr, "basename: extra operand '%s'\n", argv[3]); return 1; }
    show(argv[1], argc == 3 ? argv[2] : 0);
    return 0;
}
