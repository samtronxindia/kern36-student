/* compat.c - C library pieces the one true awk needs that kern36's libc does not have:
 * popen/pclose, single-byte mbtowc/wctomb, the fenv.h exception flags, and errno-setting
 * wrappers for exp/log/pow. See compat.h. */
#include "compat.h"
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* This file calls the C library's own exp/log/pow (compat.h renames them for awk; it is
 * force-included here too, so the names are restored after it). */
#undef exp
#undef log
#undef pow

/* ---- popen / pclose ---------------------------------------------------------------- */

/* The streams popen opened and the shell behind each. Our end of every pipe is
 * close-on-exec, so no later child (another popen, system(), a getline command) keeps it
 * open: a reader then sees end of file as soon as awk closes its end. */
struct popen_ent { FILE *f; pid_t pid; };
static struct popen_ent *pents;
static size_t npents;

FILE *popen(const char *cmd, const char *mode) {
    int reading;
    if (!cmd || !mode || (mode[0] != 'r' && mode[0] != 'w') || (mode[1] && mode[1] != 'e')) {
        errno = EINVAL;
        return NULL;
    }
    reading = mode[0] == 'r';
    struct popen_ent *grown = realloc(pents, (npents + 1) * sizeof *pents);
    if (!grown) return NULL;
    pents = grown;

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return NULL;
    int mine = reading ? fds[0] : fds[1];   /* our end */
    int theirs = reading ? fds[1] : fds[0]; /* the command's stdout or stdin */
    int target = reading ? 1 : 0;

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(fds[0]);
        close(fds[1]);
        errno = e;
        return NULL;
    }
    if (pid == 0) {
        if (theirs == target) fcntl(theirs, F_SETFD, 0);
        else if (dup2(theirs, target) < 0) _exit(127);
        execl("/bin/sh", "sh", "-c", cmd, (char *)0);
        _exit(127);
    }
    close(theirs);
    FILE *f = fdopen(mine, reading ? "r" : "w");
    if (!f) {
        int e = errno, st;
        close(mine);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
        errno = e;
        return NULL;
    }
    pents[npents].f = f;
    pents[npents].pid = pid;
    npents++;
    return f;
}

int pclose(FILE *f) {
    size_t i;
    for (i = 0; i < npents && pents[i].f != f; i++) { }
    if (i == npents) {
        errno = ECHILD;
        return -1;
    }
    pid_t pid = pents[i].pid;
    pents[i] = pents[--npents];
    fclose(f);
    int st;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return st;
}

/* ---- multibyte (the "C" locale: one byte is one character) ------------------------- */

int mbtowc(wchar_t *restrict wc, const char *restrict s, size_t n) {
    if (!s) return 0;               /* no shift states */
    if (n == 0) return -1;
    if (wc) *wc = (unsigned char)*s;
    return *s != 0;
}

int wctomb(char *s, wchar_t wc) {
    if (!s) return 0;
    if (wc < 0 || wc > 255) {
        errno = EILSEQ;
        return -1;
    }
    *s = (char)wc;
    return 1;
}

/* ---- fenv.h: SSE (MXCSR) and x87 exception flags ------------------------------------ */

int feclearexcept(int excepts) {
    unsigned int csr;
    excepts &= FE_ALL_EXCEPT;
    __asm__ volatile("stmxcsr %0" : "=m"(csr));
    csr &= ~(unsigned int)excepts;
    __asm__ volatile("ldmxcsr %0" : : "m"(csr));
    if (excepts) __asm__ volatile("fnclex"); /* x87: clears all of its flags */
    return 0;
}

int fetestexcept(int excepts) {
    unsigned int csr;
    unsigned short sw;
    __asm__ volatile("stmxcsr %0" : "=m"(csr));
    __asm__ volatile("fnstsw %0" : "=m"(sw));
    return (int)((csr | sw) & (unsigned int)excepts & FE_ALL_EXCEPT);
}

/* ---- math wrappers: set errno where a full libm would ------------------------------ */

double k36awk_exp(double x) {
    double r = exp(x);
    if (!isnan(x) && !isinf(x) && (isinf(r) || r == 0)) errno = ERANGE;
    return r;
}

double k36awk_log(double x) {
    double r = log(x);
    if (x < 0) errno = EDOM;
    else if (x == 0) errno = ERANGE;
    return r;
}

double k36awk_pow(double x, double y) {
    double r = pow(x, y);
    if (isnan(x) || isnan(y)) return r;
    if (isnan(r)) errno = EDOM;
    else if (isinf(r) && !isinf(x) && !isinf(y)) errno = ERANGE;
    else if (r == 0 && x != 0 && !isinf(x) && !isinf(y)) errno = ERANGE;
    return r;
}
