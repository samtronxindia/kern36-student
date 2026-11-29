/* glob.c - pathname expansion: "*.c" -> the sorted list of matching names.
 *
 * The pattern is split at '/' into components. Components without pattern characters
 * are taken literally; the others are matched with fnmatch() against the entries of the
 * directory reached so far. Names starting with '.' only match a pattern that starts with
 * '.' explicitly. Each matching directory is descended into for the next component, so
 * a pattern such as  src/STAR/test?.c  (STAR being *) works. Results are sorted (byte order, like the "C" locale). */
#include "sh.h"
#include <dirent.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int has_glob_chars(const char *p) {
    for (; *p; p++) {
        if (*p == '\\' && p[1]) { p++; continue; }
        if (*p == '*' || *p == '?' || *p == '[') return 1;
    }
    return 0;
}

/* Remove backslash escapes from a literal component. */
static char *unescape(const char *s, size_t n) {
    char *r = xmalloc(n + 1), *o = r;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) i++;
        *o++ = s[i];
    }
    *o = 0;
    return r;
}

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* prefix: the path built so far ("" or ending in '/'); rest: the remaining pattern. */
static void walk(const char *prefix, const char *rest, struct strvec *out) {
    while (*rest == '/') rest++;
    const char *slash = rest;
    while (*slash && *slash != '/') { if (*slash == '\\' && slash[1]) slash++; slash++; }
    size_t clen = (size_t)(slash - rest);
    int last = !*slash;
    char *comp = xstrndup(rest, clen);
    if (!has_glob_chars(comp)) {
        char *lit = unescape(rest, clen);
        size_t pl = strlen(prefix);
        char *path = xmalloc(pl + strlen(lit) + 2);
        strcpy(path, prefix);
        strcat(path, lit);
        struct stat st;
        if (lstat(path, &st) == 0) {
            if (last) sv_push(out, xstrdup(path));
            else { strcat(path, "/"); walk(path, slash, out); }
        }
        free(path);
        free(lit);
        free(comp);
        return;
    }
    DIR *d = opendir(*prefix ? prefix : ".");
    if (!d) { free(comp); return; }
    struct strvec names = { 0, 0, 0 };
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' && comp[0] != '.') continue;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            if (strcmp(comp, ".") && strcmp(comp, "..") && fnmatch(comp, e->d_name, FNM_PERIOD)) continue;
        }
        if (fnmatch(comp, e->d_name, FNM_PERIOD) == 0) sv_push(&names, xstrdup(e->d_name));
    }
    closedir(d);
    if (names.n > 1) qsort(names.v, (size_t)names.n, sizeof *names.v, cmp);
    size_t pl = strlen(prefix);
    for (int i = 0; i < names.n; i++) {
        char *path = xmalloc(pl + strlen(names.v[i]) + 2);
        strcpy(path, prefix);
        strcat(path, names.v[i]);
        if (last) { sv_push(out, path); continue; }
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            strcat(path, "/");
            if (!*slash || !slash[1]) { /* pattern ends in '/': only directories */
                sv_push(out, path);
                continue;
            }
            walk(path, slash, out);
        }
        free(path);
    }
    sv_free(&names);
    free(comp);
}

/* Appends the matches of pattern to out; returns how many there were. */
int glob_expand(const char *pattern, struct strvec *out) {
    int before = out->n;
    if (pattern[0] == '/') walk("/", pattern + 1, out);
    else walk("", pattern, out);
    return out->n - before;
}
