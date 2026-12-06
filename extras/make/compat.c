/* compat.c - pieces of the C library that pdpmake (third_party/pdpmake) uses and that
 * kern36's libc does not have: glob(), globfree(), confstr(). */
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "compat/glob.h"
#include "compat/compat.h"

size_t confstr(int name, char *buf, size_t len)
{
    static const char path[] = "/bin:/usr/bin";
    if (name != _CS_PATH)
        return 0;
    if (buf && len) {
        strncpy(buf, path, len - 1);
        buf[len - 1] = '\0';
    }
    return sizeof(path);
}

static int add(glob_t *g, size_t *cap, const char *s)
{
    if (g->gl_pathc + 2 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 16;
        char **nv = realloc(g->gl_pathv, ncap * sizeof(char *));
        if (!nv)
            return -1;
        g->gl_pathv = nv;
        *cap = ncap;
    }
    char *d = strdup(s);
    if (!d)
        return -1;
    g->gl_pathv[g->gl_pathc++] = d;
    g->gl_pathv[g->gl_pathc] = NULL;
    return 0;
}

static int has_magic(const char *s)
{
    for (; *s; s++)
        if (*s == '*' || *s == '?' || *s == '[' || *s == '\\')
            return 1;
    return 0;
}

static int cmpstr(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Expand `rest` (the remaining pattern) below `prefix` (a path that ends in '/' or is empty). */
static int expand(const char *prefix, const char *rest, glob_t *g, size_t *cap)
{
    while (*rest == '/') {                      /* collapse leading slashes into the prefix */
        size_t n = strlen(prefix);
        char *np = malloc(n + 2);
        if (!np)
            return GLOB_NOSPACE;
        strcpy(np, prefix);
        if (n == 0 || np[n - 1] != '/')
            strcat(np, "/");
        rest++;
        int r = expand(np, rest, g, cap);
        free(np);
        return r;
    }
    if (!*rest)
        return 0;
    const char *slash = strchr(rest, '/');
    size_t clen = slash ? (size_t)(slash - rest) : strlen(rest);
    char *comp = malloc(clen + 1);
    if (!comp)
        return GLOB_NOSPACE;
    memcpy(comp, rest, clen);
    comp[clen] = '\0';
    const char *after = slash ? slash : rest + clen;
    int ret = 0;

    if (!has_magic(comp)) {
        char *p = malloc(strlen(prefix) + clen + 2);
        if (!p) {
            free(comp);
            return GLOB_NOSPACE;
        }
        strcpy(p, prefix);
        strcat(p, comp);
        struct stat st;
        if (lstat(p, &st) == 0) {
            if (*after == '/') {
                strcat(p, "/");
                ret = expand(p, after, g, cap);
            } else if (add(g, cap, p) < 0) {
                ret = GLOB_NOSPACE;
            }
        }
        free(p);
        free(comp);
        return ret;
    }

    DIR *d = opendir(*prefix ? prefix : ".");
    if (!d) {
        free(comp);
        return 0;
    }
    /* collect and sort the names of this directory so results are deterministic */
    char **names = NULL;
    size_t nn = 0, ncap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' && comp[0] != '.')
            continue;
        if (fnmatch(comp, e->d_name, FNM_PERIOD) != 0)
            continue;
        if (nn + 1 > ncap) {
            size_t c2 = ncap ? ncap * 2 : 16;
            char **nv = realloc(names, c2 * sizeof(char *));
            if (!nv) {
                ret = GLOB_NOSPACE;
                break;
            }
            names = nv;
            ncap = c2;
        }
        names[nn] = strdup(e->d_name);
        if (!names[nn]) {
            ret = GLOB_NOSPACE;
            break;
        }
        nn++;
    }
    closedir(d);
    if (names)
        qsort(names, nn, sizeof(char *), cmpstr);
    for (size_t i = 0; i < nn; i++) {
        if (ret == 0) {
            char *p = malloc(strlen(prefix) + strlen(names[i]) + 2);
            if (!p) {
                ret = GLOB_NOSPACE;
            } else {
                strcpy(p, prefix);
                strcat(p, names[i]);
                if (*after == '/') {
                    struct stat st;
                    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
                        strcat(p, "/");
                        ret = expand(p, after, g, cap);
                    }
                } else if (add(g, cap, p) < 0) {
                    ret = GLOB_NOSPACE;
                }
                free(p);
            }
        }
        free(names[i]);
    }
    free(names);
    free(comp);
    return ret;
}

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *g)
{
    (void)flags;
    (void)errfunc;
    size_t cap = 0;
    g->gl_pathc = 0;
    g->gl_pathv = NULL;
    g->gl_offs = 0;
    int r = expand("", pattern, g, &cap);
    if (r != 0) {
        globfree(g);
        return r;
    }
    if (g->gl_pathc == 0) {
        globfree(g);
        return GLOB_NOMATCH;
    }
    return 0;
}

void globfree(glob_t *g)
{
    for (size_t i = 0; i < g->gl_pathc; i++)
        free(g->gl_pathv[i]);
    free(g->gl_pathv);
    g->gl_pathv = NULL;
    g->gl_pathc = 0;
}

/* popen("r") / pclose(): fork, run /bin/sh -c in the child with stdout on a pipe. Only read
 * mode is supported (that is all make's "VAR != command" needs). Children are remembered in
 * a small table keyed by file descriptor. */
#define MAXPOP 16
static struct { int fd; pid_t pid; } pops[MAXPOP];

FILE *popen(const char *cmd, const char *mode)
{
    int fds[2];
    if (!mode || mode[0] != 'r' || mode[1] != '\0') {
        errno = EINVAL;
        return NULL;
    }
    int slot = -1;
    for (int i = 0; i < MAXPOP; i++)
        if (pops[i].pid == 0) {
            slot = i;
            break;
        }
    if (slot < 0) {
        errno = EMFILE;
        return NULL;
    }
    if (pipe(fds) < 0)
        return NULL;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return NULL;
    }
    if (pid == 0) {
        close(fds[0]);
        if (fds[1] != 1) {
            dup2(fds[1], 1);
            close(fds[1]);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)0);
        _exit(127);
    }
    close(fds[1]);
    FILE *f = fdopen(fds[0], "r");
    if (!f) {
        close(fds[0]);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    pops[slot].fd = fds[0];
    pops[slot].pid = pid;
    return f;
}

int pclose(FILE *f)
{
    int fd = fileno(f), status = -1;
    pid_t pid = 0;
    for (int i = 0; i < MAXPOP; i++)
        if (pops[i].pid && pops[i].fd == fd) {
            pid = pops[i].pid;
            pops[i].pid = 0;
            break;
        }
    fclose(f);
    if (pid == 0) {
        errno = ECHILD;
        return -1;
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return status;
}
