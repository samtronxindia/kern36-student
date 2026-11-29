/* man - read kern36's manual.
 *   man [SECTION] NAME       show a page       man -k WORD   search names and NAME lines
 *   man -f NAME              one-line summary  man -w NAME   print the page's file name
 *   man -l | man -a          list every page   man -a NAME   show every page called NAME
 *   man -s SECTION NAME      same as man SECTION NAME
 * The pages are plain text files, already laid out (no troff): MANDIR/man<S>/<name>.<S>,
 * MANDIR = each directory of $MANPATH (colon separated), default /usr/share/man. The page
 * format and the sections are described in man(7) ("man 7 man"). Without a SECTION the
 * sections are searched in the order 1 8 2 5 7, then any others.
 * On a terminal, section headings are shown in bold and the page goes through a pager:
 * $MANPAGER, else $PAGER (run with sh -c), else less, else more. When standard output is
 * not a terminal the page is printed as it is. Exit status: 0, 1 if a page was not found,
 * 2 for a usage error. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <dirent.h>
#include <err.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "util.h"

static const char order[] = "18257";

struct page {
    char *name, *path, *desc;
    char *names;               /* the NAME line before " - ": "reboot, halt, poweroff" */
    char sect[8];
};
static struct page *pages;
static size_t npages, pcap;

static const char *manpath(void) {
    const char *m = getenv("MANPATH");
    return m && *m ? m : "/usr/share/man";
}

/* The NAME line: "name, alias - what it does" -> *names = "name, alias", returns the
 * description "what it does". */
static char *read_desc(const char *path, char **names) {
    *names = xstrdup("");
    FILE *f = fopen(path, "r");
    if (!f) return xstrdup("");
    char *line = NULL, *desc = NULL;
    size_t cap = 0;
    int in_name = 0;
    while (getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\n")] = 0;
        if (!in_name) { if (!strcmp(line, "NAME")) in_name = 1; continue; }
        char *s = line;
        while (*s == ' ') s++;
        if (!*s) continue;
        char *dash = strstr(s, " - ");
        desc = xstrdup(dash ? dash + 3 : s);
        if (dash) { free(*names); *names = xstrdup(s); (*names)[dash - s] = 0; }
        break;
    }
    free(line);
    fclose(f);
    return desc ? desc : xstrdup("");
}

static int sect_rank(const char *s) {
    const char *p = strchr(order, s[0]);
    return p && s[1] == 0 ? (int)(p - order) : 10 + s[0];
}

static int cmp_page(const void *a, const void *b) {
    const struct page *x = a, *y = b;
    int d = sect_rank(x->sect) - sect_rank(y->sect);
    if (d) return d;
    d = strcmp(x->sect, y->sect);
    return d ? d : strcmp(x->name, y->name);
}

/* Collect every page of every manual directory (descriptions on demand). */
static void scan(int want_desc) {
    char *mp = xstrdup(manpath());
    char *save = NULL;
    for (char *dir = strtok_r(mp, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, "man", 3) || !e->d_name[3] || strlen(e->d_name) > 6) continue;
            const char *sect = e->d_name + 3;
            char *sub = path_join(dir, e->d_name);
            DIR *sd = opendir(sub);
            if (sd) {
                struct dirent *f;
                while ((f = readdir(sd))) {
                    char *dot = strrchr(f->d_name, '.');
                    if (!dot || dot == f->d_name || strcmp(dot + 1, sect)) continue;
                    if (npages == pcap) { pcap = pcap ? pcap * 2 : 128; pages = xrealloc(pages, pcap * sizeof *pages); }
                    struct page *p = &pages[npages++];
                    p->name = xstrdup(f->d_name);
                    p->name[dot - f->d_name] = 0;
                    p->path = path_join(sub, f->d_name);
                    snprintf(p->sect, sizeof p->sect, "%s", sect);
                    p->desc = want_desc ? read_desc(p->path, &p->names) : NULL;
                    if (!want_desc) p->names = NULL;
                }
                closedir(sd);
            }
            free(sub);
        }
        closedir(d);
    }
    free(mp);
    qsort(pages, npages, sizeof *pages, cmp_page);
}

/* Find NAME in SECTION, or in the sections 1 8 2 5 7 and then any other (each section in
 * every directory of the path before the next section). Returns the path or NULL. */
static char *try_dirs(const char *name, const char *sect) {
    char *mp = xstrdup(manpath()), *save = NULL, *found = NULL;
    for (char *dir = strtok_r(mp, ":", &save); dir && !found; dir = strtok_r(NULL, ":", &save)) {
        char p[1024];
        snprintf(p, sizeof p, "%s/man%s/%s.%s", dir, sect, name, sect);
        if (access(p, R_OK) == 0) found = xstrdup(p);
    }
    free(mp);
    return found;
}

/* Is name one of the comma-separated names of page p's NAME line? */
static int has_name(const struct page *p, const char *name) {
    size_t n = strlen(name);
    for (const char *s = p->names; s && *s;) {
        while (*s == ' ' || *s == ',') s++;
        const char *e = s;
        while (*e && *e != ',') e++;
        size_t l = (size_t)(e - s);
        while (l && s[l - 1] == ' ') l--;
        if (l == n && !strncmp(s, name, n)) return 1;
        s = e;
    }
    return 0;
}

static char *find(const char *name, const char *sect) {
    if (strchr(name, '/')) return NULL;
    char *p = NULL;
    if (sect) p = try_dirs(name, sect);
    for (const char *s = order; !sect && *s && !p; s++) {
        char one[2] = { *s, 0 };
        p = try_dirs(name, one);
    }
    if (p) return p;
    if (!npages) scan(1);
    for (size_t i = 0; i < npages; i++)           /* other sections: 3, 4, 6, 9, ... */
        if (!sect && !strcmp(pages[i].name, name)) return xstrdup(pages[i].path);
    for (size_t i = 0; i < npages; i++)           /* a name on another page's NAME line */
        if ((!sect || !strcmp(pages[i].sect, sect)) && has_name(&pages[i], name)) return xstrdup(pages[i].path);
    return NULL;
}

static int is_heading(const char *s, size_t n) {
    if (!n || !isupper((unsigned char)s[0])) return 0;
    for (size_t i = 0; i < n; i++)
        if (!isupper((unsigned char)s[i]) && s[i] != ' ' && s[i] != '-' && s[i] != '/') return 0;
    return 1;
}

/* Copy the page to out, with headings in bold if bold is set. */
static int emit(const char *path, FILE *out, int bold) {
    FILE *f = fopen(path, "r");
    if (!f) { warn("%s", path); return 1; }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) > 0) {
        size_t l = (size_t)n - (line[n - 1] == '\n');
        if (bold && is_heading(line, l)) fprintf(out, "\x1b[1m%.*s\x1b[0m\n", (int)l, line);
        else fwrite(line, 1, (size_t)n, out);
    }
    free(line);
    fclose(f);
    return ferror(out) ? 1 : 0;
}

static int on_path(const char *prog) {
    const char *p = getenv("PATH");
    char *copy = xstrdup(p && *p ? p : "/bin:/sbin:/usr/bin");
    char *save = NULL;
    int ok = 0;
    for (char *d = strtok_r(copy, ":", &save); d && !ok; d = strtok_r(NULL, ":", &save)) {
        char *f = path_join(d, prog);
        ok = access(f, X_OK) == 0;
        free(f);
    }
    free(copy);
    return ok;
}

/* Show the pages through the pager. */
static int show(char **paths, int n) {
    if (!isatty(1)) {
        int st = 0;
        for (int i = 0; i < n; i++) st |= emit(paths[i], stdout, 0);
        return st;
    }
    const char *pager = getenv("MANPAGER");
    if (!pager || !*pager) pager = getenv("PAGER");
    if (!pager || !*pager) pager = on_path("less") ? "less" : on_path("more") ? "more" : NULL;
    if (!pager || !strcmp(pager, "cat")) {
        int st = 0;
        for (int i = 0; i < n; i++) st |= emit(paths[i], stdout, 1);
        return st;
    }
    int fd[2];
    if (pipe(fd) < 0) err(1, "pipe");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) err(1, "fork");
    if (pid == 0) {
        dup2(fd[0], 0);
        close(fd[0]);
        close(fd[1]);
        execl("/bin/sh", "sh", "-c", pager, (char *)NULL);
        execlp("sh", "sh", "-c", pager, (char *)NULL);
        warn("cannot run the pager %s", pager);
        _exit(127);
    }
    close(fd[0]);
    signal(SIGPIPE, SIG_IGN);                 /* the user may quit the pager early */
    FILE *out = fdopen(fd[1], "w");
    if (!out) err(1, "fdopen");
    for (int i = 0; i < n; i++) {
        if (i) fputs("\n", out);
        emit(paths[i], out, 1);
    }
    fclose(out);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return 0;
}

static int not_found(const char *name, const char *sect) {
    if (sect) fprintf(stderr, "No manual entry for %s in section %s\n", name, sect);
    else fprintf(stderr, "No manual entry for %s\n", name);
    char p[512];
    const char *where = NULL;
    snprintf(p, sizeof p, "/bin/%s", name);
    if (!strchr(name, '/') && access(p, X_OK) == 0) where = "/bin";
    snprintf(p, sizeof p, "/sbin/%s", name);
    if (!where && !strchr(name, '/') && access(p, X_OK) == 0) where = "/sbin";
    if (where) fprintf(stderr, "%s is a program in %s: try '%s --help', or 'man -k %s' to search the manual\n",
                       name, where, name, name);
    else fprintf(stderr, "Try 'man -k %s' to search the manual, or 'man -l' to list it.\n", name);
    return 1;
}

static void summary(const struct page *p) {
    char left[64];
    snprintf(left, sizeof left, "%s (%s)", p->name, p->sect);
    printf("%-20s - %s\n", left, p->desc);
}

static int ci_contains(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return 1;
    for (; *hay; hay++)
        if (!strncasecmp(hay, needle, n)) return 1;
    return 0;
}

static const char *sect_title(const char *s) {
    if (!strcmp(s, "1")) return "commands (programs in /bin)";
    if (!strcmp(s, "2")) return "system calls";
    if (!strcmp(s, "3")) return "library functions";
    if (!strcmp(s, "4")) return "devices";
    if (!strcmp(s, "5")) return "file formats";
    if (!strcmp(s, "6")) return "games";
    if (!strcmp(s, "7")) return "overviews and conventions";
    if (!strcmp(s, "8")) return "administration commands (programs in /sbin)";
    return "other";
}

static void usage(FILE *f) {
    fprintf(f, "usage: man [SECTION] NAME      show a manual page\n"
               "       man -s SECTION NAME     the same\n"
               "       man -k WORD             search page names and descriptions\n"
               "       man -f NAME             one-line description of NAME\n"
               "       man -w NAME             where the page is (-w alone: the search path)\n"
               "       man -l                  list every page by section\n"
               "       man -a [NAME]           every page called NAME (no NAME: like -l)\n"
               "Start with: man man, and man 7 man.\n");
}

static int is_section(const char *s) {
    if (!*s || strlen(s) > 3) return 0;
    if (!isdigit((unsigned char)s[0])) return 0;
    for (const char *p = s + 1; *p; p++) if (!isalnum((unsigned char)*p)) return 0;
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--help")) { usage(stdout); return 0; }
    int c, mode = 0;
    const char *sect = NULL;
    while ((c = getopt(argc, argv, "kfwlas:h")) != -1) {
        switch (c) {
        case 'k': case 'f': case 'w': case 'l': case 'a': mode = c; break;
        case 's': sect = optarg; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    char **args = argv + optind;
    int nargs = argc - optind;
    if (!sect && nargs >= 2 && is_section(args[0]) && mode != 'k') { sect = args[0]; args++; nargs--; }
    if (mode == 'l' || (mode == 'a' && nargs == 0)) {
        scan(1);
        const char *last = "";
        for (size_t i = 0; i < npages; i++) {
            if (sect && strcmp(pages[i].sect, sect)) continue;
            if (strcmp(last, pages[i].sect)) {
                printf("%sSection %s: %s\n", *last ? "\n" : "", pages[i].sect, sect_title(pages[i].sect));
                last = pages[i].sect;
            }
            printf("  %-14s %s\n", pages[i].name, pages[i].desc);
        }
        if (!npages) { fprintf(stderr, "man: no manual pages in %s\n", manpath()); return 1; }
        return 0;
    }
    if (mode == 'w' && nargs == 0) { printf("%s\n", manpath()); return 0; }
    if (nargs == 0) { usage(stderr); return 2; }
    if (mode == 'k' || mode == 'f') {
        scan(1);
        int status = 0;
        for (int a = 0; a < nargs; a++) {
            int hits = 0;
            for (size_t i = 0; i < npages; i++) {
                struct page *p = &pages[i];
                if (sect && strcmp(p->sect, sect)) continue;
                int m = mode == 'f' ? !strcmp(p->name, args[a]) || has_name(p, args[a])
                                    : ci_contains(p->name, args[a]) || ci_contains(p->names, args[a]) ||
                                      ci_contains(p->desc, args[a]);
                if (m) { summary(p); hits++; }
            }
            if (!hits) { fprintf(stderr, "%s: nothing appropriate.\n", args[a]); status = 1; }
        }
        return status;
    }
    int status = 0;
    char **show_list = NULL;
    int nshow = 0, cap = 0;
    for (int a = 0; a < nargs; a++) {
        const char *name = args[a];
        if (mode == 'a') {
            if (!npages) scan(1);
            int hits = 0;
            for (size_t i = 0; i < npages; i++) {
                if ((strcmp(pages[i].name, name) && !has_name(&pages[i], name)) || (sect && strcmp(pages[i].sect, sect))) continue;
                if (nshow == cap) { cap = cap ? cap * 2 : 16; show_list = xrealloc(show_list, (size_t)cap * sizeof *show_list); }
                show_list[nshow++] = pages[i].path;
                hits++;
            }
            if (!hits) status = not_found(name, sect);
            continue;
        }
        char *p = find(name, sect);
        if (!p) { status = not_found(name, sect); continue; }
        if (mode == 'w') { printf("%s\n", p); continue; }
        if (nshow == cap) { cap = cap ? cap * 2 : 16; show_list = xrealloc(show_list, (size_t)cap * sizeof *show_list); }
        show_list[nshow++] = p;
    }
    if (nshow) status |= show(show_list, nshow);
    return status;
}
