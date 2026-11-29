#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* execve: arguments, environment, auxiliary vector, "#!" scripts, error cases, and what
 * exec resets (signal handlers, FS base, FPU state) or keeps (pid, ignored signals).
 * Modes (argv[1]): "args-mode" checks what the parent passed; "interp-arg" is the script
 * test; "noop" exits 0 at once (used by t_forkleak and m_proc). */
#include "tlib.h"

#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_ENTRY 9
#define AT_RANDOM 25
#define AT_EXECFN 31
extern char _start[];

static long parse(const char *s) { long v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }
static void fmt(char *b, long v) { char t[24]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) *b++ = t[--n]; *b = 0; }

static int args_mode(int argc, char **argv, char **envp) {
    int bad = 0;
#define WANT(c) do { if (!(c)) { tprintf("  args-mode: failed %s\n", #c); bad++; } } while (0)
    WANT(argc == 5);
    WANT(!strcmp(argv[0], "t_exec"));
    WANT(!strcmp(argv[2], "hello world"));
    WANT(!strcmp(argv[3], ""));
    WANT(parse(argv[4]) == t_getpid());              /* exec keeps the pid */
    WANT(argv[5] == 0);
    WANT(envp[0] && !strcmp(envp[0], "FOO=bar"));
    WANT(envp[1] && !strcmp(envp[1], "EMPTY="));
    WANT(envp[2] == 0);
    WANT(((unsigned long)t_initial_sp & 15) == 0);   /* psABI: 16-byte aligned at _start */
    WANT(getauxval(AT_PAGESZ) == 4096);
    WANT(getauxval(AT_ENTRY) == (unsigned long)_start);
    WANT(getauxval(AT_PHENT) == 56);
    unsigned long phnum = getauxval(AT_PHNUM);
    unsigned int *ph = (unsigned int *)getauxval(AT_PHDR);
    WANT(phnum > 0 && ph);
    int loads = 0;
    for (unsigned long i = 0; ph && i < phnum; i++) if (ph[i * 14] == 1) loads++;
    WANT(loads >= 1);
    unsigned char *rnd = (unsigned char *)getauxval(AT_RANDOM);
    int nz = 0;
    for (int i = 0; rnd && i < 16; i++) nz |= rnd[i];
    WANT(rnd && nz);
    const char *fn = (const char *)getauxval(AT_EXECFN);
    WANT(fn && !strcmp(fn, "/ptest/t_exec"));
    /* handlers reset to default, ignored stays ignored */
    struct k_sigaction o;
    t_sigaction(SIGUSR1, 0, &o);
    WANT(o.handler == SIG_DFL);
    t_sigaction(SIGUSR2, 0, &o);
    WANT(o.handler == SIG_IGN);
    unsigned long fs = 1;
    sc2(SYS_arch_prctl, 0x1003, &fs);
    WANT(fs == 0);
    unsigned int mxcsr = 0; unsigned short fcw = 0;
    __asm__ volatile("stmxcsr %0; fnstcw %1" : "=m"(mxcsr), "=m"(fcw));
    WANT(mxcsr == 0x1F80 && fcw == 0x37F);
    return bad ? 1 : 0x22;
}

static int script_mode(int argc, char **argv) {
    /* "#!/ptest/t_exec   interp-arg  " run as: script_args a1 a2 */
    if (argc == 5 && !strcmp(argv[0], "/ptest/t_exec") && !strcmp(argv[1], "interp-arg") &&
        !strcmp(argv[2], "/ptest/script_args") && !strcmp(argv[3], "a1") && !strcmp(argv[4], "a2"))
        return 0x33;
    for (int i = 0; i < argc; i++) tprintf("  script argv[%d] = '%s'\n", i, argv[i]);
    return 1;
}

static void h(int s) { (void)s; }

static long try_exec(const char *path, char *const *av) {
    long pid = t_fork();
    if (pid == 0) {
        static char *ev[] = { "FOO=bar", "EMPTY=", 0 };
        long r = t_execve(path, av, ev);
        t_exit((int)(-r) & 0xff);
    }
    int st = 0;
    t_wait4(pid, &st, 0);
    return st;
}

int main(int argc, char **argv, char **envp) {
    if (argc > 1 && !strcmp(argv[1], "args-mode")) return args_mode(argc, argv, envp);
    if (argc > 1 && !strcmp(argv[1], "interp-arg")) return script_mode(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "noop")) return 0;

    /* exec with arguments and environment, from a child that set handlers and FS base */
    long pid = t_fork();
    if (pid == 0) {
        install(SIGUSR1, (void *)h, 0);
        struct k_sigaction ign = { SIG_IGN, 0, 0, 0 };
        t_sigaction(SIGUSR2, &ign, 0);
        sc2(SYS_arch_prctl, 0x1002, 0x12345000);
        __asm__ volatile("mov $0x7F80, %%eax; mov %%eax, -4(%%rsp); ldmxcsr -4(%%rsp)" ::: "rax", "memory");
        char pidbuf[24];
        fmt(pidbuf, t_getpid());
        char *av[] = { "t_exec", "args-mode", "hello world", "", pidbuf, 0 };
        char *ev[] = { "FOO=bar", "EMPTY=", 0 };
        t_execve("/ptest/t_exec", av, ev);
        t_exit(99);
    }
    int st = 0;
    t_wait4(pid, &st, 0);
    CHECKEQ(st, 0x22 << 8);

    /* "#!" script with an interpreter argument */
    char *sav[] = { "script_args", "a1", "a2", 0 };
    CHECKEQ(try_exec("/ptest/script_args", sav), 0x33 << 8);
    /* errors: the caller survives and gets -errno */
    char *nav[] = { "x", 0 };
    CHECKEQ(try_exec("/ptest/loop_script", nav), ELOOP << 8);
    CHECKEQ(try_exec("/ptest/garbage", nav), ENOEXEC << 8);
    CHECKEQ(try_exec("/ptest/trunc_elf", nav), ENOEXEC << 8);
    CHECKEQ(try_exec("/ptest/does-not-exist", nav), ENOENT << 8);
    CHECKEQ(try_exec("/ptest", nav), EACCES << 8);
    CHECKEQ(t_execve("", nav, 0), -ENOENT);
    CHECKEQ(t_execve((const char *)8, nav, 0), -EFAULT);
    CHECKEQ(t_execve((const char *)0xffff800000000000UL, nav, 0), -EFAULT);
    CHECKEQ(t_execve("/ptest/t_exec", (char *const *)16, 0), -EFAULT);
    char *badav[] = { "x", (char *)0xffffffff80000000UL, 0 };
    CHECKEQ(t_execve("/ptest/t_exec", badav, 0), -EFAULT);
    /* E2BIG: 80 copies of a 4 KiB string = 320 KiB > the 256 KiB limit */
    static char big[4096];
    memset(big, 'x', sizeof big - 1);
    static char *bigv[90];
    for (int i = 0; i < 80; i++) bigv[i] = big;
    CHECKEQ(t_execve("/ptest/t_exec", bigv, 0), -E2BIG);
    /* a long but legal argument list: 40 x 4 KiB */
    bigv[0] = "t_exec"; bigv[1] = "noop";
    for (int i = 2; i < 42; i++) bigv[i] = big;
    bigv[42] = 0;
    CHECKEQ(try_exec("/ptest/t_exec", bigv), 0);
    /* NULL argv and envp are accepted (argc = 0) */
    pid = t_fork();
    if (pid == 0) { t_execve("/ptest/t_hello", 0, 0); t_exit(98); }
    t_wait4(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) != 98);
    return t_failures ? 1 : 0;
}
#endif
