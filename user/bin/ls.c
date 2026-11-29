/* ls - list directory contents.
 *   -l long format   -a all (with . and ..)   -A almost all   -1 one per line   -C columns
 *   -R recursive   -h human sizes   -d directories themselves   -F type marks (/ * @)
 *   -r reverse   -t by time   -S by size   -i inode numbers   --color[=auto|always|never]
 * Columns (when standard output is a terminal) use the terminal width; names are
 * coloured on a terminal (directories blue, links cyan, executables green). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <err.h>
#include <getopt.h>
#include <sys/stat.h>
#include "util.h"

static int opt_long, opt_all, opt_almost, opt_one, opt_cols, opt_rec, opt_human, opt_dir, opt_class,
           opt_rev, opt_time, opt_size, opt_inode, opt_color;
static int status;
static time_t now;

struct ent {
    char *name;      /* as displayed */
    char *path;      /* for stat and recursion */
    struct stat st;
    int ok;          /* stat succeeded */
    char *link;      /* symlink target (-l) */
    int link_dir;    /* the link points to a directory */
    int link_ok;
    mode_t link_mode;
};

static int cmp_ent(const void *a, const void *b) {
    const struct ent *x = a, *y = b;
    int r = 0;
    if (opt_time) {
        if (x->st.st_mtim.tv_sec != y->st.st_mtim.tv_sec) r = x->st.st_mtim.tv_sec > y->st.st_mtim.tv_sec ? -1 : 1;
        else if (x->st.st_mtim.tv_nsec != y->st.st_mtim.tv_nsec) r = x->st.st_mtim.tv_nsec > y->st.st_mtim.tv_nsec ? -1 : 1;
    } else if (opt_size && x->st.st_size != y->st.st_size) {
        r = x->st.st_size > y->st.st_size ? -1 : 1;
    }
    if (!r) r = strcmp(x->name, y->name);
    return opt_rev ? -r : r;
}

static const char *color_of(const struct ent *e) {
    mode_t m = e->st.st_mode;
    if (S_ISLNK(m)) return e->link_ok || !opt_long ? "\x1b[01;36m" : "\x1b[40;31;01m";
    if (S_ISDIR(m)) return "\x1b[01;34m";
    if (S_ISCHR(m) || S_ISBLK(m)) return "\x1b[40;33;01m";
    if (S_ISFIFO(m)) return "\x1b[40;33m";
    if (S_ISREG(m) && (m & 0111)) return "\x1b[01;32m";
    return 0;
}

static char class_char(const struct ent *e) {
    mode_t m = e->st.st_mode;
    if (S_ISDIR(m)) return '/';
    if (S_ISLNK(m)) return '@';
    if (S_ISFIFO(m)) return '|';
    if (S_ISSOCK(m)) return '=';
    if (S_ISREG(m) && (m & 0111)) return '*';
    return 0;
}

/* Print a name with colour and type mark; returns the visible width. */
static int print_name(const struct ent *e) {
    const char *c = opt_color && e->ok ? color_of(e) : 0;
    if (c) fputs(c, stdout);
    fputs(e->name, stdout);
    if (c) fputs("\x1b[0m", stdout);
    int w = (int)strlen(e->name);
    if (opt_class && e->ok) {
        char k = class_char(e);
        if (k && !(opt_long && S_ISLNK(e->st.st_mode))) { putchar(k); w++; }
    }
    return w;
}

static int load(struct ent *e, const char *name, const char *path) {
    e->name = xstrdup(name);
    e->path = xstrdup(path);
    e->link = 0;
    e->link_ok = 0;
    e->link_dir = 0;
    e->ok = lstat(path, &e->st) == 0;
    if (!e->ok) {
        warn("cannot access '%s'", path);
        return -1;
    }
    if (S_ISLNK(e->st.st_mode)) {
        struct stat t;
        if (stat(path, &t) == 0) { e->link_ok = 1; e->link_dir = S_ISDIR(t.st_mode); e->link_mode = t.st_mode; }
        if (opt_long) {
            char buf[1024];
            ssize_t n = readlink(path, buf, sizeof buf - 1);
            if (n >= 0) { buf[n] = 0; e->link = xstrdup(buf); }
        }
    }
    return 0;
}

static void free_ents(struct ent *v, int n) {
    for (int i = 0; i < n; i++) { free(v[i].name); free(v[i].path); free(v[i].link); }
    free(v);
}

static int digits(unsigned long v) { int d = 1; while (v >= 10) { v /= 10; d++; } return d; }

static void size_text(const struct ent *e, char *buf, size_t cap) {
    if (S_ISCHR(e->st.st_mode) || S_ISBLK(e->st.st_mode))
        snprintf(buf, cap, "%u, %u", major(e->st.st_rdev), minor(e->st.st_rdev));
    else if (opt_human) human_size((uint64_t)e->st.st_size, buf, cap);
    else snprintf(buf, cap, "%ld", (long)e->st.st_size);
}

static void list_long(struct ent *v, int n, int total_line) {
    int wl = 1, wu = 1, wg = 1, ws = 1, wi = 1;
    unsigned long blocks = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i].ok) continue;
        char sz[32];
        size_text(&v[i], sz, sizeof sz);
        int d = digits(v[i].st.st_nlink);
        if (d > wl) wl = d;
        int u = (int)strlen(user_name(v[i].st.st_uid)); if (u > wu) wu = u;
        int g = (int)strlen(group_name(v[i].st.st_gid)); if (g > wg) wg = g;
        int s = (int)strlen(sz); if (s > ws) ws = s;
        int in = digits(v[i].st.st_ino); if (in > wi) wi = in;
        blocks += (unsigned long)v[i].st.st_blocks;
    }
    if (total_line) {
        if (opt_human) {
            char t[32];
            human_size((uint64_t)blocks * 512, t, sizeof t);
            printf("total %s\n", t);
        } else {
            printf("total %lu\n", (blocks + 1) / 2);
        }
    }
    for (int i = 0; i < n; i++) {
        struct ent *e = &v[i];
        if (!e->ok) continue;
        char mode[11], sz[32], date[32];
        mode_string(e->st.st_mode, mode);
        size_text(e, sz, sizeof sz);
        struct tm tm;
        time_t t = e->st.st_mtim.tv_sec;
        localtime_r(&t, &tm);
        /* recent files (within six months) show the time, others the year */
        if (t > now - 15778476 && t <= now + 60) strftime(date, sizeof date, "%b %e %H:%M", &tm);
        else strftime(date, sizeof date, "%b %e  %Y", &tm);
        if (opt_inode) printf("%*lu ", wi, (unsigned long)e->st.st_ino);
        printf("%s %*lu %-*s %-*s %*s %s ", mode, wl, (unsigned long)e->st.st_nlink, wu,
               user_name(e->st.st_uid), wg, group_name(e->st.st_gid), ws, sz, date);
        print_name(e);
        if (e->link) {
            printf(" -> ");
            if (opt_color && e->link_ok) {
                struct ent t2 = *e;
                t2.st.st_mode = e->link_mode;
                t2.name = e->link;
                const char *c = color_of(&t2);
                if (c) fputs(c, stdout);
                fputs(e->link, stdout);
                if (c) fputs("\x1b[0m", stdout);
            } else {
                fputs(e->link, stdout);
            }
            if (opt_class && e->link_ok) {
                struct ent t2 = *e;
                t2.st.st_mode = e->link_mode;
                char k = class_char(&t2);
                if (k) putchar(k);
            }
        }
        putchar('\n');
    }
}

static int name_width(const struct ent *e) {
    int w = (int)strlen(e->name);
    if (opt_class && e->ok && class_char(e)) w++;
    if (opt_inode) w += digits(e->st.st_ino) + 1;
    return w;
}

/* Columns, filled top to bottom like GNU ls: the most columns that fit the width. */
static void list_columns(struct ent *v, int n) {
    if (n == 0) return;
    int width = term_width(1);
    int *w = xmalloc(sizeof *w * (size_t)n);
    for (int i = 0; i < n; i++) w[i] = name_width(&v[i]);
    int best_cols = 1, best_rows = n;
    int *colw = xmalloc(sizeof *colw * (size_t)n);
    for (int cols = n; cols > 1; cols--) {
        int rows = (n + cols - 1) / cols;
        int real_cols = (n + rows - 1) / rows;
        int total = 0;
        for (int c = 0; c < real_cols; c++) {
            int m = 0;
            for (int r = 0; r < rows; r++) {
                int i = c * rows + r;
                if (i < n && w[i] > m) m = w[i];
            }
            total += m + (c < real_cols - 1 ? 2 : 0);
        }
        if (total < width) { best_cols = real_cols; best_rows = rows; break; }
    }
    for (int c = 0; c < best_cols; c++) {
        colw[c] = 0;
        for (int r = 0; r < best_rows; r++) {
            int i = c * best_rows + r;
            if (i < n && w[i] > colw[c]) colw[c] = w[i];
        }
    }
    for (int r = 0; r < best_rows; r++) {
        for (int c = 0; c < best_cols; c++) {
            int i = c * best_rows + r;
            if (i >= n) break;
            if (opt_inode) printf("%lu ", (unsigned long)v[i].st.st_ino);
            print_name(&v[i]);
            int next = (c + 1) * best_rows + r;
            if (next < n) for (int s = w[i]; s < colw[c] + 2; s++) putchar(' ');
        }
        putchar('\n');
    }
    free(w);
    free(colw);
}

static void list(struct ent *v, int n, int total_line) {
    qsort(v, (size_t)n, sizeof *v, cmp_ent);
    if (opt_long) list_long(v, n, total_line);
    else if (opt_one || !opt_cols) {
        for (int i = 0; i < n; i++) {
            if (!v[i].ok) continue;
            if (opt_inode) printf("%lu ", (unsigned long)v[i].st.st_ino);
            print_name(&v[i]);
            putchar('\n');
        }
    } else list_columns(v, n);
}

static void list_dir(const char *path, int header, int first) {
    DIR *d = opendir(path);
    if (!d) {
        warn("cannot open directory '%s'", path);
        status = status < 2 ? 2 : status;
        return;
    }
    struct ent *v = 0;
    int n = 0, cap = 0;
    struct dirent *de;
    errno = 0;
    while ((de = readdir(d))) {
        const char *nm = de->d_name;
        if (nm[0] == '.') {
            if (!opt_all && !opt_almost) continue;
            if (opt_almost && (!strcmp(nm, ".") || !strcmp(nm, ".."))) continue;
        }
        if (n == cap) { cap = cap ? cap * 2 : 64; v = xrealloc(v, sizeof *v * (size_t)cap); }
        char *p = path_join(path, nm);
        if (load(&v[n], nm, p) < 0) status = 1;
        free(p);
        n++;
    }
    if (errno) { warn("reading directory '%s'", path); status = 1; }
    closedir(d);
    if (header) printf("%s%s:\n", first ? "" : "\n", path);
    list(v, n, 1);
    if (opt_rec) {
        for (int i = 0; i < n; i++) {
            if (!v[i].ok || !S_ISDIR(v[i].st.st_mode)) continue;
            if (!strcmp(v[i].name, ".") || !strcmp(v[i].name, "..")) continue;
            list_dir(v[i].path, 1, 0);
        }
    }
    free_ents(v, n);
}

int main(int argc, char **argv) {
    static struct option lo[] = { { "color", optional_argument, 0, 'K' }, { "all", no_argument, 0, 'a' },
                                  { "help", no_argument, 0, 'H' }, { 0, 0, 0, 0 } };
    int c;
    int color = -1;
    opt_cols = isatty(1);
    while ((c = getopt_long(argc, argv, "laA1CRhdFrtSi", lo, 0)) != -1) {
        switch (c) {
        case 'l': opt_long = 1; break;
        case 'a': opt_all = 1; opt_almost = 0; break;
        case 'A': opt_almost = 1; opt_all = 0; break;
        case '1': opt_one = 1; opt_cols = 0; break;
        case 'C': opt_cols = 1; opt_one = 0; break;
        case 'R': opt_rec = 1; break;
        case 'h': opt_human = 1; break;
        case 'd': opt_dir = 1; break;
        case 'F': opt_class = 1; break;
        case 'r': opt_rev = 1; break;
        case 't': opt_time = 1; break;
        case 'S': opt_size = 1; break;
        case 'i': opt_inode = 1; break;
        case 'K':
            if (!optarg || !strcmp(optarg, "always") || !strcmp(optarg, "yes")) color = 1;
            else if (!strcmp(optarg, "never") || !strcmp(optarg, "no")) color = 0;
            else color = -1;
            break;
        case 'H':
            printf("usage: ls [-laA1CRhdFrtSi] [--color[=WHEN]] [FILE...]\n");
            return 0;
        default:
            fprintf(stderr, "usage: ls [-laA1CRhdFrtSi] [--color[=WHEN]] [FILE...]\n");
            return 2;
        }
    }
    opt_color = color == -1 ? isatty(1) && getenv("TERM") && strcmp(getenv("TERM"), "dumb") : color;
    if (color == -1 && isatty(1) && !getenv("TERM")) opt_color = 1;  /* the kern36 console */
    now = time(0);
    int nops = argc - optind;
    char *dot[] = { ".", 0 };
    char **ops = nops ? argv + optind : dot;
    if (!nops) nops = 1;
    /* files first (as one listing), then directories one by one */
    struct ent *files = xmalloc(sizeof *files * (size_t)nops);
    int nf = 0;
    struct ent *dirs = xmalloc(sizeof *dirs * (size_t)nops);
    int nd = 0;
    for (int i = 0; i < nops; i++) {
        struct ent e;
        if (load(&e, ops[i], ops[i]) < 0) {
            status = 2;
            free(e.name); free(e.path);
            continue;
        }
        int isdir = S_ISDIR(e.st.st_mode) || (S_ISLNK(e.st.st_mode) && e.link_dir && !opt_long);
        if (isdir && !opt_dir) dirs[nd++] = e;
        else files[nf++] = e;
    }
    if (nf) list(files, nf, 0);
    qsort(dirs, (size_t)nd, sizeof *dirs, cmp_ent);
    for (int i = 0; i < nd; i++) {
        int header = nops > 1 || opt_rec;
        if (header && (nf || i)) putchar('\n');
        list_dir(dirs[i].path, header, 1);
    }
    free_ents(files, nf);
    free_ents(dirs, nd);
    if (fflush(stdout) == EOF || ferror(stdout)) { warn("write error"); return 2; }
    return status;
}
