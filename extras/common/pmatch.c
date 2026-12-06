/* pmatch.c - pgrep and pkill (one program, two faces), from scratch for kern36.
 *
 * kern36 has no /proc. The process list comes from k36_procinfo(2) (pid, parent, user, state,
 * start time, command NAME of at most 31 characters); the full command line is NOT available,
 * so -f and -a are refused. Signals are sent with kill(2).
 *
 * The pattern is a small regular expression (no regex.h on kern36): see pgrep(1).
 * Exit status as procps: 0 something matched (pkill: and was signalled), 1 nothing matched,
 * 2 usage error, 3 other error. Never matches or signals itself. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <pwd.h>
#include <k36.h>
#include "pmatch.h"

/* ---------------------------------------------------------------- the regular expression */

struct re { const char *end; int icase, exact; };

/* Length of the atom at p: an escaped character, a [set] or one character. */
static int atom_len(const char *p, const char *end) {
    if (*p == '\\' && p + 1 < end) return 2;
    if (*p == '[') {
        const char *q = p + 1;
        if (q < end && *q == '^') q++;
        if (q < end && *q == ']') q++;              /* a ] first is part of the set */
        while (q < end && *q != ']') q++;
        if (q < end) return (int)(q - p) + 1;
    }
    return 1;                                       /* a lone [ or \ is a plain character */
}

static int fold(const struct re *r, int c) { return r->icase ? tolower((unsigned char)c) : c; }

static int atom_match(const struct re *r, const char *p, int alen, int c) {
    if (*p == '.' && alen == 1) return 1;
    if (*p == '\\' && alen == 2) return fold(r, p[1]) == fold(r, c);
    if (*p == '[' && alen > 1) {
        const char *q = p + 1, *e = p + alen - 1;   /* e points at the closing ] */
        int neg = 0, hit = 0;
        if (*q == '^') { neg = 1; q++; }
        for (; q < e; q++) {
            int lo = (unsigned char)*q;
            if (q + 2 < e && q[1] == '-') {
                int hi = (unsigned char)q[2];
                int cc = fold(r, c);
                if ((cc >= lo && cc <= hi) || (r->icase && (toupper(c) >= lo && toupper(c) <= hi))) hit = 1;
                q += 2;
            } else if (fold(r, lo) == fold(r, c)) hit = 1;
        }
        return hit != neg;
    }
    return fold(r, *p) == fold(r, c);
}

static int here(const struct re *r, const char *p, const char *s) {
    if (p == r->end) return r->exact ? *s == 0 : 1;
    if (*p == '$' && p + 1 == r->end) return *s == 0;
    int alen = atom_len(p, r->end);
    const char *q = p + alen;
    char quant = q < r->end ? *q : 0;
    if (quant == '*' || quant == '+') {
        if (quant == '+') {
            if (!*s || !atom_match(r, p, alen, (unsigned char)*s)) return 0;
            s++;
        }
        for (;;) {
            if (here(r, q + 1, s)) return 1;
            if (!*s || !atom_match(r, p, alen, (unsigned char)*s)) return 0;
            s++;
        }
    }
    if (quant == '?') {
        if (*s && atom_match(r, p, alen, (unsigned char)*s) && here(r, q + 1, s + 1)) return 1;
        return here(r, q + 1, s);
    }
    return *s && atom_match(r, p, alen, (unsigned char)*s) && here(r, q, s + 1);
}

static int alt_match(const char *p, const char *end, const char *s, int exact, int icase) {
    struct re r = { end, icase, exact };
    if (p < end && *p == '^') {
        p++;
        return here(&r, p, s);
    }
    if (exact) return here(&r, p, s);
    do { if (here(&r, p, s)) return 1; } while (*s++);
    return 0;
}

int pm_match(const char *pat, const char *name, int exact, int icase) {
    const char *start = pat;
    for (const char *p = pat;; p++) {
        if (*p == '\\' && p[1]) { p++; continue; }
        if (*p == '[') {                            /* skip a set, so a | inside it is a letter */
            int l = atom_len(p, pat + strlen(pat));
            p += l - 1;
            continue;
        }
        if (*p == '|' || !*p) {
            if (alt_match(start, p, name, exact, icase)) return 1;
            if (!*p) return 0;
            start = p + 1;
        }
    }
}

/* ---------------------------------------------------------------------- the program */

struct proc { int pid, ppid; unsigned uid; char state; uint64_t start_ms; char name[32]; };

static int usage(int kill_mode) {
    if (kill_mode)
        fprintf(stderr, "usage: pkill [-SIGNAL | -s SIGNAL] [-x] [-i] [-v] [-n | -o] [-c] [-u USER[,USER...]] [-P PPID[,PPID...]] [PATTERN]\n");
    else
        fprintf(stderr, "usage: pgrep [-x] [-i] [-v] [-n | -o] [-c] [-l] [-d DELIM] [-u USER[,USER...]] [-P PPID[,PPID...]] [PATTERN]\n");
    return 2;
}

static const char *prog;
static void warnf(const char *fmt, const char *a, int e) {
    fprintf(stderr, "%s: ", prog);
    fprintf(stderr, fmt, a);
    if (e) fprintf(stderr, ": %s", strerror(e));
    fputc('\n', stderr);
}

static int cmp_pid(const void *a, const void *b) {
    const struct proc *x = a, *y = b;
    return (x->pid > y->pid) - (x->pid < y->pid);
}

/* Parse "a,b,c" of numbers/names into ids[] (users: name or uid; parents: numbers). */
static int parse_ids(const char *list, int users, unsigned **ids, int *n) {
    char *copy = strdup(list), *save = NULL;
    if (!copy) return 3;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        unsigned long v;
        char *end;
        errno = 0;
        v = strtoul(tok, &end, 10);
        if (*tok && !*end && isdigit((unsigned char)*tok) && !errno && v <= 0x7fffffffUL) {
            /* a number */
        } else if (users) {
            struct passwd *pw = getpwnam(tok);
            if (!pw) { warnf("invalid user name: %s", tok, 0); free(copy); return 2; }
            v = pw->pw_uid;
        } else {
            warnf("invalid process id: %s", tok, 0); free(copy); return 2;
        }
        unsigned *nw = realloc(*ids, (size_t)(*n + 1) * sizeof **ids);
        if (!nw) { free(copy); return 3; }
        *ids = nw;
        nw[(*n)++] = (unsigned)v;
    }
    free(copy);
    if (!*n) { warnf("empty list: %s", list, 0); return 2; }
    return 0;
}

static int in_list(const unsigned *ids, int n, unsigned v) {
    for (int i = 0; i < n; i++) if (ids[i] == v) return 1;
    return 0;
}

int pm_main(int argc, char **argv, int kill_mode) {
    prog = kill_mode ? "pkill" : "pgrep";
    int sig = SIGTERM, c;
    int exact = 0, icase = 0, invert = 0, newest = 0, oldest = 0, count = 0, list = 0;
    const char *delim = "\n";
    unsigned *uids = NULL, *ppids = NULL;
    int nuids = 0, nppids = 0, rc;

    /* pkill -9 PATTERN / pkill -KILL PATTERN: a signal as the first word. Real options are
     * lower-case letters, signals start with a digit or an upper-case letter. */
    if (kill_mode && argc > 1 && argv[1][0] == '-' && (isdigit((unsigned char)argv[1][1]) || isupper((unsigned char)argv[1][1]))) {
        sig = sig_number(argv[1] + 1);
        if (sig < 0) { warnf("unknown signal: %s", argv[1] + 1, 0); return 2; }
        argv[1] = argv[0];
        argv++; argc--;
    }
    const char *optstr = kill_mode ? "s:xfaivnocu:P:l" : "xfailvnocd:u:P:";
    while ((c = getopt(argc, argv, optstr)) != -1) {
        switch (c) {
        case 's':
            sig = sig_number(optarg);
            if (sig < 0) { warnf("unknown signal: %s", optarg, 0); return 2; }
            break;
        case 'x': exact = 1; break;
        case 'i': icase = 1; break;
        case 'v': invert = 1; break;
        case 'n': newest = 1; break;
        case 'o': oldest = 1; break;
        case 'c': count = 1; break;
        case 'l': if (kill_mode) return usage(kill_mode); list = 1; break;
        case 'd': delim = optarg; break;
        case 'f': case 'a':
            warnf("-%s needs the full command line, which kern36 does not provide (only the process name)",
                  c == 'f' ? "f" : "a", 0);
            return 2;
        case 'u':
            if ((rc = parse_ids(optarg, 1, &uids, &nuids))) return rc;
            break;
        case 'P':
            if ((rc = parse_ids(optarg, 0, &ppids, &nppids))) return rc;
            break;
        default: return usage(kill_mode);
        }
    }
    if (newest && oldest) { warnf("-n and -o cannot be used together%s", "", 0); return 2; }
    if (argc - optind > 1) return usage(kill_mode);
    const char *pat = optind < argc ? argv[optind] : NULL;
    if (!pat && !nuids && !nppids) return usage(kill_mode);

    struct k36_procinfo pi;
    if (k36_procinfo(0, &pi) < 0 && errno == ENOSYS) {
        warnf("this kernel has no k36_procinfo system call (%s works on kern36 only)", prog, 0);
        return 3;
    }
    struct proc *all = NULL;
    int n = 0, cap = 0;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++) {
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            struct proc *nw = realloc(all, (size_t)cap * sizeof *all);
            if (!nw) { warnf("out of memory%s", "", 0); free(all); return 3; }
            all = nw;
        }
        all[n].pid = pi.pid; all[n].ppid = pi.ppid; all[n].uid = pi.uid;
        all[n].state = (char)pi.state; all[n].start_ms = pi.start_ms;
        memcpy(all[n].name, pi.name, sizeof all[n].name);
        all[n].name[sizeof all[n].name - 1] = 0;
        n++;
    }
    qsort(all, (size_t)n, sizeof *all, cmp_pid);

    /* select */
    int self = getpid();
    struct proc **sel = malloc((size_t)(n + 1) * sizeof *sel);
    if (!sel) { warnf("out of memory%s", "", 0); free(all); return 3; }
    int ns = 0;
    for (int i = 0; i < n; i++) {
        struct proc *p = &all[i];
        if (p->pid == self || p->state == 'Z') continue;
        int ok = 1;
        if (pat && !pm_match(pat, p->name, exact, icase)) ok = 0;
        if (ok && nuids && !in_list(uids, nuids, p->uid)) ok = 0;
        if (ok && nppids && !in_list(ppids, nppids, (unsigned)p->ppid)) ok = 0;
        if (ok != !invert) continue;
        sel[ns++] = p;
    }
    if ((newest || oldest) && ns > 1) {
        struct proc *best = sel[0];
        for (int i = 1; i < ns; i++) {
            struct proc *p = sel[i];
            int later = p->start_ms > best->start_ms || (p->start_ms == best->start_ms && p->pid > best->pid);
            if (newest ? later : !later) best = p;
        }
        sel[0] = best;
        ns = 1;
    }

    int status = ns ? 0 : 1;
    if (!kill_mode) {
        if (count) printf("%d\n", ns);
        else for (int i = 0; i < ns; i++) {
            if (list) printf("%d %s", sel[i]->pid, sel[i]->name);
            else printf("%d", sel[i]->pid);
            if (i + 1 < ns) fputs(delim, stdout);
        }
        if (!count && ns) fputc('\n', stdout);
    } else {
        int done = 0, failed = 0;
        for (int i = 0; i < ns; i++) {
            if (kill((pid_t)sel[i]->pid, sig) == 0) done++;
            else if (errno != ESRCH) {
                fprintf(stderr, "pkill: killing pid %d (%s) failed: %s\n", sel[i]->pid, sel[i]->name, strerror(errno));
                failed++;
            }
        }
        if (count) printf("%d\n", done);
        status = done ? 0 : (failed ? 3 : 1);
    }
    if (fflush(stdout) || ferror(stdout)) { warnf("write error%s", "", errno); status = 3; }
    free(sel); free(all); free(uids); free(ppids);
    return status;
}
