/* demo - list and run the lecture demonstrations in /usr/demo.
 *
 *   demo                 list the demos with one line each
 *   demo NAME [ARG...]   run /usr/demo/NAME
 *   demo -i NAME         show what NAME demonstrates (the comment at the top of its source)
 *
 * Each demo is a small program that makes one operating-systems concept visible in a few
 * seconds. Its source is in /usr/demo/src/NAME.c; the comment at the top says what it
 * shows, the OSTEP chapter, which viewer to run it under (narrate, schedwatch, procwatch,
 * ...) and what to point at. docs/observing.md has the full list. */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR_DEMO "/usr/demo"

/* The first line of the source's comment: "/" "* NAME - what it shows." */
static void summary(const char *name, char *out, size_t cap) {
    char path[256], line[256];
    snprintf(path, sizeof path, DIR_DEMO "/src/%s.c", name);
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(line, sizeof line, f)) {
        char *s = line;
        if (!strncmp(s, "/*", 2)) s += 2;
        while (*s == ' ') s++;
        size_t n = strlen(name);
        if (!strncmp(s, name, n) && !strncmp(s + n, " - ", 3)) s += n + 3;
        s[strcspn(s, "\n")] = 0;
        snprintf(out, cap, "%s", s);
    }
    fclose(f);
}

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int list(void) {
    DIR *d = opendir(DIR_DEMO);
    if (!d) { fprintf(stderr, "demo: %s: %s\n", DIR_DEMO, strerror(errno)); return 1; }
    char *names[256];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 256) {
        char path[300];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, DIR_DEMO "/%s", e->d_name);
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode) || !(st.st_mode & 0111)) continue;
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], cmp);
    printf("Demos in %s (run: demo NAME; what it shows: demo -i NAME):\n", DIR_DEMO);
    for (int i = 0; i < n; i++) {
        char s[200];
        summary(names[i], s, sizeof s);
        printf("  %-24s %s\n", names[i], s);
    }
    return 0;
}

static int info(const char *name) {
    char path[256], line[256];
    snprintf(path, sizeof path, DIR_DEMO "/src/%s.c", name);
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "demo: %s: %s\n", path, strerror(errno)); return 1; }
    while (fgets(line, sizeof line, f)) {
        fputs(line, stdout);
        if (strstr(line, "*/")) break;
    }
    fclose(f);
    printf("(source: %s)\n", path);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return list();
    if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
        fprintf(stderr, "usage: demo                list the demos\n"
                        "       demo NAME [ARG...]  run one\n"
                        "       demo -i NAME        what it shows and how to use it\n");
        return 2;
    }
    if (!strcmp(argv[1], "-i")) {
        if (argc != 3) { fprintf(stderr, "usage: demo -i NAME\n"); return 2; }
        return info(argv[2]);
    }
    if (strchr(argv[1], '/')) { fprintf(stderr, "demo: %s: not a demo name\n", argv[1]); return 2; }
    char path[256];
    snprintf(path, sizeof path, DIR_DEMO "/%s", argv[1]);
    argv[1] = path;
    execv(path, argv + 1);
    fprintf(stderr, "demo: %s: %s (demo lists them)\n", argv[1], strerror(errno));
    return 127;
}
