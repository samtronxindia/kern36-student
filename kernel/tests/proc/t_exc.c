#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* Hostile user code: every fault must kill only the offending process, with the right signal. */
#include "tlib.h"
#pragma GCC diagnostic ignored "-Winfinite-recursion"
#pragma GCC diagnostic ignored "-Warray-bounds"

static void c_null(void *a) { (void)a; *(volatile int *)0 = 1; }
static void c_null_read(void *a) { (void)a; (void)*(volatile int *)8; }
static void c_rotext(void *a) { (void)a; *(volatile char *)(unsigned long)c_null = 0; }
static void c_kread(void *a) { (void)a; (void)*(volatile long *)0xffffffff80000000UL; }
static void c_kwrite(void *a) { (void)a; *(volatile long *)0xffff800000100000UL = 1; }
static void c_kjump(void *a) { (void)a; ((void (*)(void))0xffffffff80001000UL)(); }
static void c_noncanon(void *a) { (void)a; ((void (*)(void))0x0000900000000000UL)(); }
static void c_noncanon_read(void *a) { (void)a; (void)*(volatile long *)0x8000000000000000UL; }
static void c_hlt(void *a) { (void)a; __asm__ volatile("hlt"); }
static void c_cli(void *a) { (void)a; __asm__ volatile("cli"); }
static void c_inb(void *a) { (void)a; unsigned char v; __asm__ volatile("inb $0x60, %0" : "=a"(v)); }
static void c_wrmsr(void *a) { (void)a; __asm__ volatile("wrmsr" : : "c"(0xC0000082), "a"(0), "d"(0)); }
static void c_movcr3(void *a) { (void)a; __asm__ volatile("mov %%rax, %%cr3" : : "a"(0)); }
static void c_lgdt(void *a) { (void)a; char d[10] = { 0 }; __asm__ volatile("lgdt %0" : : "m"(d)); }
static void c_ud2(void *a) { (void)a; __asm__ volatile("ud2"); }
static void c_div0(void *a) { (void)a; volatile int z = 0, x = 5; x = x / z; }
static void c_divovf(void *a) {
    (void)a;
    __asm__ volatile("mov $0x8000000000000000, %%rax\n cqo\n mov $-1, %%rcx\n idiv %%rcx" ::: "rax", "rdx", "rcx");
}
static void c_int3(void *a) { (void)a; __asm__ volatile("int3"); }
static void c_int80(void *a) { (void)a; __asm__ volatile("int $0x80"); }   /* DPL 0 gate: #GP */
static int deep(int n) { volatile char buf[4096]; buf[0] = (char)n; return deep(n + 1) + buf[0]; }
static void c_overflow(void *a) { (void)a; deep(0); }
static void c_nxstack(void *a) {
    (void)a;
    volatile unsigned char code[16] = { 0xc3 };          /* ret */
    ((void (*)(void))code)();
}
static void c_nxheap(void *a) {
    (void)a;
    unsigned char *m = t_mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
    m[0] = 0xc3;
    ((void (*)(void))m)();
}
static void c_badsigreturn(void *a) {
    (void)a;
    unsigned long frame[64];
    memset(frame, 0, sizeof frame);
    frame[5 + 16] = 0x0000800000000000UL;               /* uc_mcontext.rip: non-canonical */
    __asm__ volatile("mov %0, %%rsp\n mov $15, %%eax\n syscall" : : "r"(frame) : "memory");
}
static void c_badrsp_sigreturn(void *a) {
    (void)a;
    __asm__ volatile("mov $0x10, %%rsp\n mov $15, %%eax\n syscall" ::: "memory");
}
static void c_syscall_badstack(void *a) {
    (void)a;
    /* A system call with a garbage RSP: the kernel must not care; we then exit normally. */
    __asm__ volatile("mov %%rsp, %%rbx\n mov $0xdead0000dead, %%rsp\n mov $39, %%eax\n syscall\n mov %%rbx, %%rsp"
                     ::: "rax", "rbx", "rcx", "r11", "memory");
    t_exit(0);
}
static void c_exec_ret(void *a) { (void)a; ((void (*)(void))0)(); }     /* call NULL */
static void c_jump_stackless(void *a) {
    (void)a;
    __asm__ volatile("xor %%esp, %%esp\n push %%rax" ::: "memory");   /* RSP=0, then push */
}

struct ccase { const char *name; void (*fn)(void *); int sig; };
static const struct ccase cases[] = {
    { "null write", c_null, SIGSEGV }, { "null read", c_null_read, SIGSEGV },
    { "write to text", c_rotext, SIGSEGV }, { "read kernel", c_kread, SIGSEGV },
    { "write kernel HHDM", c_kwrite, SIGSEGV }, { "jump to kernel", c_kjump, SIGSEGV },
    { "jump non-canonical", c_noncanon, SIGSEGV }, { "read non-canonical", c_noncanon_read, SIGSEGV },
    { "hlt", c_hlt, SIGSEGV }, { "cli", c_cli, SIGSEGV }, { "inb", c_inb, SIGSEGV },
    { "wrmsr", c_wrmsr, SIGSEGV }, { "mov cr3", c_movcr3, SIGSEGV }, { "lgdt", c_lgdt, SIGSEGV },
    { "ud2", c_ud2, SIGILL }, { "divide by zero", c_div0, SIGFPE }, { "idiv overflow", c_divovf, SIGFPE },
    { "int3", c_int3, SIGTRAP }, { "int 0x80", c_int80, SIGSEGV },
    { "stack overflow", c_overflow, SIGSEGV }, { "exec NX stack", c_nxstack, SIGSEGV },
    { "exec NX heap", c_nxheap, SIGSEGV }, { "bad rt_sigreturn rip", c_badsigreturn, SIGSEGV },
    { "rt_sigreturn bad rsp", c_badrsp_sigreturn, SIGSEGV }, { "syscall with bad rsp", c_syscall_badstack, 0 },
    { "call NULL", c_exec_ret, SIGSEGV }, { "push with rsp=0", c_jump_stackless, SIGSEGV },
};

int main(void) {
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int st = run_child(cases[i].fn, 0);
        int ok = cases[i].sig ? (WIFSIGNALED(st) && WTERMSIG(st) == cases[i].sig)
                              : (WIFEXITED(st) && WEXITSTATUS(st) == 0);
        tprintf("  %s -> status %x %s\n", cases[i].name, st, ok ? "ok" : "WRONG");
        if (!ok) t_failures++;
    }
    /* We are still alive and the kernel too. */
    CHECK(t_getpid() > 1);
    return t_failures ? 1 : 0;
}
#endif
