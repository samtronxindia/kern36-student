/* t_stress: stress and fuzz helper for t_io.
 *   t_stress cycles N     N times: fork a child that opens files, a directory, /dev nodes,
 *                         pipes and dups, writes into a pipe, and exits WITHOUT closing
 *                         anything; the parent waits. Exercises exit-time cleanup.
 *   t_stress fuzz SEED N  N random calls of the I/O system calls (owner I), with random
 *                         descriptors, flags, sizes and pointers (valid, NULL, kernel,
 *                         unmapped, crossing the end of a mapping). Paths are relative names
 *                         made of 'a', 'b', '.' only, so it stays inside its directory.
 *                         Progress goes to /fuzzprog every 25 calls.
 *   t_stress cleanfuzz    remove what the fuzzer created in /fuzz (and stray names in /). */
#include "sys.h"

static int atoi_(const char *s) { int v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }

static int cycles(int n) {
    for (int i = 0; i < n; i++) {
        long pid = sys_fork();
        if (pid < 0) return 2;
        if (pid == 0) {
            int p[2];
            sys_open("/iot/f2", K_O_RDONLY, 0);
            sys_open("/dev/null", K_O_RDWR, 0);
            sys_open("/dev/zero", K_O_RDONLY, 0);
            sys_open("/iot", K_O_RDONLY | K_O_DIRECTORY, 0);
            sys_pipe(p);
            sys_write(p[1], "abc", 3);
            sc1(SYS_dup, p[0]);
            sc2(SYS_dup2, p[1], 40);
            sc1(SYS_chdir, "/iot");
            if (i % 50 == 0) {           /* a grandchild that inherits everything */
                long g = sys_fork();
                if (g == 0) sys_exit(0);
                int st;
                sys_wait4((int)g, &st, 0);
            }
            sys_exit(0);
        }
        int p[2];
        if (sys_pipe(p) == 0) { sys_close(p[0]); sys_close(p[1]); }
        long fd = sys_open("/iot/f2", K_O_RDONLY, 0);
        if (fd >= 0) sys_close((int)fd);
        int st = 0;
        if (sys_wait4((int)pid, &st, 0) != pid || !WIFEXITED(st)) return 3;
    }
    return 0;
}

/* ---- fuzzer --------------------------------------------------------------------------- */
static const int calls[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 16, 17, 18, 19, 20, 21, 22, 32, 33, 72, 74, 75, 76, 77, 79,
    80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 137, 138, 162, 217, 257,
    258, 262, 263, 264, 265, 266, 267, 268, 269, 280, 292, 293, 1001,
    /* not fuzzed: mount (165) and umount2 (166) - an unmount of "/" would end the test */
};
static char scratch[65536];
static struct k_iovec iovs[8];

static void sanitize(void) {
    for (size_t i = 0; i < sizeof scratch; i++) if (scratch[i] == '/') scratch[i] = 'a';
}

static long arg(uint64_t *s) {
    uint64_t r = rnd(s);
    switch (r % 14) {
    case 0: return 0;
    case 1: return (long)(rnd(s) % 8);
    case 2: return (long)(rnd(s) % 48);
    case 3: return rnd(s) & 1 ? -1 : K_AT_FDCWD;
    case 4: return (long)(scratch + rnd(s) % sizeof scratch);
    case 5: return (long)scratch;
    case 6: return (long)(0xffff800000000000ull + (rnd(s) % (1ull << 30)));
    case 7: return (long)rnd(s);
    case 8: return 1l << (40 + rnd(s) % 23);
    case 9: return (long)(scratch + sizeof scratch - rnd(s) % 16);
    case 10: return (long)(rnd(s) & 0x7ffff);                    /* flag-like bits */
    case 11: return (long)iovs;
    case 12: return (long)(rnd(s) % 70000);                      /* sizes */
    default: return (long)(0x7f0000000000ull + (rnd(s) % (1ull << 32)));  /* unmapped user */
    }
}

static void progress(long n) {
    long fd = sys_open("/fuzzprog", K_O_CREAT | K_O_WRONLY | K_O_TRUNC, 0644);
    if (fd < 0) return;
    char b[24];
    int k = fmt(b, sizeof b, "%ld\n", n);
    sys_write((int)fd, b, (size_t)k);
    sys_close((int)fd);
}

static int fuzz(uint64_t seed, int n) {
    uint64_t s = seed * 0x9e3779b97f4a7c15ull + 1;
    static const char alpha[] = "ab.\0ab";
    for (size_t i = 0; i < sizeof scratch; i++) scratch[i] = alpha[rnd(&s) % 6];
    for (int i = 0; i < n; i++) {
        if (i % 25 == 0) progress(i);
        for (int k = 0; k < 8; k++) {
            iovs[k].iov_base = (uint64_t)arg(&s);
            iovs[k].iov_len = rnd(&s) % 3 ? rnd(&s) % 5000 : (uint64_t)arg(&s);
        }
        int nr = calls[rnd(&s) % (sizeof calls / sizeof calls[0])];
        long a[6];
        for (int k = 0; k < 6; k++) a[k] = arg(&s);
        sc6(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
        sanitize();
        if (rnd(&s) % 16 == 0) sc1(SYS_chdir, "/fuzz");
    }
    progress(n);
    return 0;
}

/* ---- cleanup --------------------------------------------------------------------------- */
static void rm_tree(int dirfd, int depth) {
    static char buf[4096];
    if (depth > 20) return;
    for (int pass = 0; pass < 50; pass++) {
        sys_lseek(dirfd, 0, 0);
        long n = sc3(SYS_getdents64, dirfd, buf, sizeof buf);
        if (n <= 0) return;
        int removed = 0;
        for (long pos = 0; pos < n;) {
            struct k_dirent64 *d = (struct k_dirent64 *)(buf + pos);
            pos += d->d_reclen;
            if (!scmp(d->d_name, ".") || !scmp(d->d_name, "..")) continue;
            char name[256];
            fmt(name, sizeof name, "%s", d->d_name);
            if (d->d_type == K_DT_DIR) {
                long sub = sc4(SYS_openat, dirfd, name, K_O_RDONLY | K_O_DIRECTORY | K_O_NOFOLLOW, 0);
                if (sub >= 0) { rm_tree((int)sub, depth + 1); sys_close((int)sub); }
                if (sc3(SYS_unlinkat, dirfd, name, K_AT_REMOVEDIR) == 0) removed++;
            } else if (sc3(SYS_unlinkat, dirfd, name, 0) == 0) {
                removed++;
            }
        }
        if (!removed) return;
    }
}

static int fuzzy_name(const char *s) {
    if (!scmp(s, ".") || !scmp(s, "..") || !*s) return 0;
    for (; *s; s++) if (*s != 'a' && *s != 'b' && *s != '.') return 0;
    return 1;
}

static int cleanfuzz(void) {
    long d = sys_open("/fuzz", K_O_RDONLY | K_O_DIRECTORY, 0);
    if (d >= 0) { rm_tree((int)d, 0); sys_close((int)d); }
    sc1(SYS_unlink, "/fuzzprog");
    /* names the fuzzer may have made in / after a chdir("..") */
    static char buf[8192];
    long r = sys_open("/", K_O_RDONLY | K_O_DIRECTORY, 0);
    long n = sc3(SYS_getdents64, r, buf, sizeof buf);
    for (long pos = 0; pos < n;) {
        struct k_dirent64 *e = (struct k_dirent64 *)(buf + pos);
        pos += e->d_reclen;
        if (!fuzzy_name(e->d_name)) continue;
        char path[300];
        fmt(path, sizeof path, "/%s", e->d_name);
        if (e->d_type == K_DT_DIR) {
            long sub = sys_open(path, K_O_RDONLY | K_O_DIRECTORY | K_O_NOFOLLOW, 0);
            if (sub >= 0) { rm_tree((int)sub, 0); sys_close((int)sub); }
            sc1(SYS_rmdir, path);
        } else {
            sc1(SYS_unlink, path);
        }
    }
    sys_close((int)r);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !scmp(argv[1], "cycles")) return cycles(atoi_(argv[2]));
    if (argc >= 4 && !scmp(argv[1], "fuzz")) return fuzz((uint64_t)atoi_(argv[2]), atoi_(argv[3]));
    if (argc >= 2 && !scmp(argv[1], "cleanfuzz")) return cleanfuzz();
    return 64;
}
