/* t_getprocname - lab 3 test program: calls k36_getprocname in many ways and prints one
 * line per case:  CASE ret=R errno=NAME buf="..." [extra]
 *   t_getprocname good      valid calls (self, own pid, parent, every process, exact fit)
 *   t_getprocname errors    ESRCH and ERANGE cases (buffer must stay untouched)
 *   t_getprocname BADCASE   one bad pointer: null, unmapped, readonly, kernel, straddle */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <k36.h>
#include <k36_labs.h>

static const char *ename(int e) {
    switch (e) {
    case 0: return "0";
    case ESRCH: return "ESRCH";
    case ERANGE: return "ERANGE";
    case EFAULT: return "EFAULT";
    case ENOSYS: return "ENOSYS";
    case EINVAL: return "EINVAL";
    default: return "other";
    }
}

static void call(const char *what, int pid, char *buf, long len) {
    errno = 0;
    long r = k36_getprocname(pid, buf, (size_t)len);
    int e = errno;
    printf("%s ret=%ld errno=%s", what, r, r < 0 ? ename(e) : "0");
    if (r >= 0 && buf) printf(" buf=\"%.40s\"", buf);
    printf("\n");
}

static const char *name_of(int pid) {
    static struct k36_procinfo pi;
    for (int i = 0; k36_procinfo(i, &pi) == 0; i++)
        if (pi.pid == pid) return pi.name;
    return "?";
}

static int unused_pid(void) {
    for (int pid = 30000; pid < 32000; pid++) {
        struct k36_procinfo pi;
        int used = 0;
        for (int i = 0; k36_procinfo(i, &pi) == 0; i++)
            if (pi.pid == pid) used = 1;
        if (!used) return pid;
    }
    return 32000;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "good";
    char buf[64];
    if (!strcmp(mode, "good")) {
        memset(buf, 'x', sizeof buf);
        call("self", 0, buf, 32);
        memset(buf, 'x', sizeof buf);
        call("ownpid", getpid(), buf, 32);
        memset(buf, 'x', sizeof buf);
        call("parent", getppid(), buf, 32);
        printf("parent-ps name=\"%s\"\n", name_of(getppid()));
        size_t need = strlen(name_of(getpid())) + 1;
        memset(buf, 'x', sizeof buf);
        call("exact", 0, buf, (long)need);
        /* every process in the system, compared with what ps sees */
        struct k36_procinfo pi;
        int n = 0, bad = 0;
        for (int i = 0; k36_procinfo(i, &pi) == 0; i++) {
            char b[32];
            long r = k36_getprocname(pi.pid, b, sizeof b);
            n++;
            if (r != (long)strlen(pi.name) || strcmp(b, pi.name) != 0) {
                if (!bad) printf("all-mismatch pid=%d ps=\"%s\" ret=%ld got=\"%.31s\"\n", pi.pid, pi.name, r, r >= 0 ? b : "");
                bad++;
            }
        }
        printf("all n=%d bad=%d\n", n, bad);
    } else if (!strcmp(mode, "errors")) {
        int nopid = unused_pid();
        call("nopid", nopid, buf, 32);
        call("negpid", -1, buf, 32);
        size_t len = strlen(name_of(getpid()));
        memset(buf, 'x', sizeof buf);
        call("short", 0, buf, (long)len);
        int untouched = 1;
        for (size_t i = 0; i < sizeof buf; i++) if (buf[i] != 'x') untouched = 0;
        printf("short-untouched %d\n", untouched);
        call("zero", 0, buf, 0);
        call("neglen", 0, buf, -1);
    } else {
        char *p = 0;
        if (!strcmp(mode, "null")) p = 0;
        else if (!strcmp(mode, "unmapped")) p = (char *)0x10000;
        else if (!strcmp(mode, "readonly")) p = (char *)"a string literal lives in read-only memory";
        else if (!strcmp(mode, "kernel")) p = (char *)0xffffffff80100000UL;
        else if (!strcmp(mode, "straddle")) {
            /* the last 4 bytes of a mapped page, followed by an unmapped page */
            char *m = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            munmap(m + 4096, 4096);
            p = m + 4096 - 4;
        } else {
            fprintf(stderr, "unknown mode %s\n", mode);
            return 2;
        }
        call(mode, 0, p, 32);
        printf("alive\n");
    }
    return 0;
}
