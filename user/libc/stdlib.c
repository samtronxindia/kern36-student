/* stdlib.c - number conversion, sorting and searching, random numbers, small helpers. */
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <inttypes.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include "internal.h"

/* ---- string to integer ------------------------------------------------------------ */
/* Shared parser: optional spaces and sign, optional 0x/0 prefix (base 0 or 16), digits.
 * Returns the magnitude (saturated at `limit` with *overflow set), sets *neg and *end. */
static unsigned long long parse_ull(const char *s, char **end, int base, int *neg,
                                    unsigned long long limit, int *overflow) {
    const char *p = s;
    *neg = 0;
    *overflow = 0;
    if (base < 0 || base == 1 || base > 36) { errno = EINVAL; if (end) *end = (char *)s; return 0; }
    while (isspace((unsigned char)*p)) p++;
    if (*p == '+' || *p == '-') *neg = *p++ == '-';
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
        isxdigit((unsigned char)p[2])) {
        p += 2;
        base = 16;
    } else if (base == 0) {
        base = *p == '0' ? 8 : 10;
    }
    unsigned long long v = 0;
    const char *digits = p;
    for (;; p++) {
        int c = (unsigned char)*p, d;
        if (isdigit(c)) d = c - '0';
        else if (isalpha(c)) d = tolower(c) - 'a' + 10;
        else break;
        if (d >= base) break;
        if (v > (limit - (unsigned)d) / (unsigned)base) *overflow = 1;
        else v = v * (unsigned)base + (unsigned)d;
    }
    if (p == digits) { if (end) *end = (char *)s; return 0; } /* no digits at all */
    if (end) *end = (char *)p;
    return v;
}

long long strtoll(const char *restrict s, char **restrict end, int base) {
    int neg, ovf;
    unsigned long long v = parse_ull(s, end, base, &neg, ULLONG_MAX, &ovf);
    if (ovf || (!neg && v > (unsigned long long)LLONG_MAX) || (neg && v > (unsigned long long)LLONG_MAX + 1)) {
        errno = ERANGE;
        return neg ? LLONG_MIN : LLONG_MAX;
    }
    return neg ? (long long)(0 - v) : (long long)v;
}
long strtol(const char *restrict s, char **restrict end, int base) { return strtoll(s, end, base); }
intmax_t strtoimax(const char *s, char **end, int base) { return strtoll(s, end, base); }

unsigned long long strtoull(const char *restrict s, char **restrict end, int base) {
    int neg, ovf;
    unsigned long long v = parse_ull(s, end, base, &neg, ULLONG_MAX, &ovf);
    if (ovf) { errno = ERANGE; return ULLONG_MAX; }
    return neg ? 0 - v : v; /* C says a minus sign negates in the unsigned type */
}
unsigned long strtoul(const char *restrict s, char **restrict end, int base) { return strtoull(s, end, base); }
uintmax_t strtoumax(const char *s, char **end, int base) { return strtoull(s, end, base); }

int atoi(const char *s) { return (int)strtol(s, 0, 10); }
long atol(const char *s) { return strtol(s, 0, 10); }
long long atoll(const char *s) { return strtoll(s, 0, 10); }

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }
div_t div(int a, int b) { div_t r = { a / b, a % b }; return r; }
ldiv_t ldiv(long a, long b) { ldiv_t r = { a / b, a % b }; return r; }
lldiv_t lldiv(long long a, long long b) { lldiv_t r = { a / b, a % b }; return r; }

/* ---- qsort: quicksort, median-of-three pivot, insertion sort for short runs ---------- */
static void swap_bytes(char *a, char *b, size_t n) {
    while (n--) { char t = *a; *a++ = *b; *b++ = t; }
}

static void insertion_sort(char *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(base + (j - 1) * size, base + j * size) > 0; j--)
            swap_bytes(base + (j - 1) * size, base + j * size, size);
}

void qsort(void *b, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    char *base = b;
    while (n > 12) {
        char *lo = base, *mid = base + (n / 2) * size, *hi = base + (n - 1) * size;
        /* order lo <= mid <= hi, then use mid as the pivot (kept at lo) */
        if (cmp(mid, lo) < 0) swap_bytes(mid, lo, size);
        if (cmp(hi, mid) < 0) {
            swap_bytes(hi, mid, size);
            if (cmp(mid, lo) < 0) swap_bytes(mid, lo, size);
        }
        swap_bytes(lo, mid, size);
        /* Hoare-style partition around the pivot at lo */
        size_t i = 0, j = n;
        for (;;) {
            do i++; while (i < n && cmp(base + i * size, lo) < 0);
            do j--; while (cmp(base + j * size, lo) > 0);
            if (i >= j) break;
            swap_bytes(base + i * size, base + j * size, size);
        }
        swap_bytes(lo, base + j * size, size);
        /* recurse into the smaller part, loop on the larger: O(log n) stack */
        size_t left = j, right = n - j - 1;
        if (left < right) {
            qsort(base, left, size, cmp);
            base += (j + 1) * size;
            n = right;
        } else {
            qsort(base + (j + 1) * size, right, size, cmp);
            n = left;
        }
    }
    insertion_sort(base, n, size, cmp);
}

void *bsearch(const void *key, const void *base, size_t n, size_t size,
              int (*cmp)(const void *, const void *)) {
    const char *b = base;
    while (n > 0) {
        const char *mid = b + (n / 2) * size;
        int c = cmp(key, mid);
        if (c == 0) return (void *)mid;
        if (c > 0) { b = mid + size; n = n - n / 2 - 1; }
        else n /= 2;
    }
    return 0;
}

/* ---- random numbers: a 64-bit linear congruential generator (Knuth's MMIX constants),
 * returning the high 31 bits, which are the best-distributed ones. ------------------- */
static uint64_t rand_state = 1;
void srand(unsigned seed) { rand_state = seed; }
int rand(void) {
    rand_state = rand_state * 6364136223846793005ull + 1442695040888963407ull;
    return (int)(rand_state >> 33);
}
long random(void) { return rand(); }
void srandom(unsigned seed) { srand(seed); }

/* ---- abort and assert ------------------------------------------------------------- */
_Noreturn void abort(void) {
    fflush(stdout);
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGABRT);
    sigprocmask(SIG_UNBLOCK, &s, 0);
    raise(SIGABRT);
    signal(SIGABRT, SIG_DFL);   /* the handler returned: insist */
    raise(SIGABRT);
    _exit(127);
}

void __assert_fail(const char *expr, const char *file, int line, const char *func) {
    fprintf(stderr, "%s: %s:%d: %s: Assertion `%s' failed.\n", __progname, file, line, func, expr);
    abort();
}

/* ---- temporary files ---------------------------------------------------------------- */
static int fill_template(char *tmpl) {
    size_t n = strlen(tmpl);
    if (n < 6 || strcmp(tmpl + n - 6, "XXXXXX")) { errno = EINVAL; return -1; }
    static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    static uint64_t counter;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t v = (uint64_t)ts.tv_nsec ^ ((uint64_t)getpid() << 32) ^ (counter++ * 0x9e3779b97f4a7c15ull);
    for (int i = 0; i < 6; i++) { tmpl[n - 6 + i] = chars[v % 62]; v /= 62; v ^= v << 13; }
    return 0;
}

int mkstemp(char *tmpl) {
    for (int tries = 0; tries < 100; tries++) {
        if (fill_template(tmpl) < 0) return -1;
        int fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

char *mkdtemp(char *tmpl) {
    for (int tries = 0; tries < 100; tries++) {
        if (fill_template(tmpl) < 0) return 0;
        if (mkdir(tmpl, 0700) == 0) return tmpl;
        if (errno != EEXIST) return 0;
    }
    return 0;
}

/* ---- realpath: resolve ".", ".." and symbolic links, component by component --------- */
char *realpath(const char *restrict path, char *restrict resolved) {
    char *out = resolved ? resolved : malloc(PATH_MAX);
    char *work = malloc(PATH_MAX * 2);
    if (!out || !work) { if (!resolved) free(out); free(work); errno = ENOMEM; return 0; }
    int links = 0;
    if (strlen(path) >= PATH_MAX) { errno = ENAMETOOLONG; goto fail; }
    if (!*path) { errno = ENOENT; goto fail; }
    if (path[0] == '/') { strcpy(work, path); out[0] = 0; }
    else {
        if (!getcwd(out, PATH_MAX)) goto fail;
        if (!strcmp(out, "/")) out[0] = 0;
        strcpy(work, path);
    }
    char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *e = strchrnul(p, '/');
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') { p = e; continue; }
        if (len == 2 && p[0] == '.' && p[1] == '.') {
            char *slash = strrchr(out, '/');
            if (slash) *slash = 0;
            p = e;
            continue;
        }
        size_t ol = strlen(out);
        if (ol + 1 + len >= PATH_MAX) { errno = ENAMETOOLONG; goto fail; }
        out[ol] = '/';
        memcpy(out + ol + 1, p, len);
        out[ol + 1 + len] = 0;
        struct stat st;
        if (lstat(out, &st) < 0) goto fail;
        if (S_ISLNK(st.st_mode)) {
            if (++links > 40) { errno = ELOOP; goto fail; }
            char target[PATH_MAX];
            ssize_t n = readlink(out, target, sizeof target - 1);
            if (n < 0) goto fail;
            target[n] = 0;
            size_t rest = strlen(e);
            if ((size_t)n + rest + 1 >= PATH_MAX * 2) { errno = ENAMETOOLONG; goto fail; }
            /* new work = target + rest of the path */
            memmove(work + n, e, rest + 1);
            memcpy(work, target, (size_t)n);
            p = work;
            if (target[0] == '/') out[0] = 0;
            else out[ol] = 0;
            continue;
        }
        if (*e && !S_ISDIR(st.st_mode)) { errno = ENOTDIR; goto fail; }
        p = e;
    }
    if (!out[0]) strcpy(out, "/");
    free(work);
    return out;
fail:
    if (!resolved) free(out);
    free(work);
    return 0;
}
