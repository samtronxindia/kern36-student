#ifndef KFS_KERNEL /* user-space test: empty in the kernel build (see wrap.sh) */
/* The system call path: hello through write(1) (or debug_puts), identifiers, uname,
 * register preservation across a system call (Linux ABI: everything but RAX, RCX, R11). */
#include "tlib.h"

static int regs_preserved(void) {
    unsigned long out[12];
    /* Load known values into every callee-visible register, do a system call (getpid),
     * and check that RBX, RBP, RDI, RSI, RDX, R8-R10, R12-R15 still hold them. */
    __asm__ volatile(
        "push %%rbp\n"
        "mov $0x1111, %%rbx\n mov $0x2222, %%rbp\n mov $0x4444, %%rsi\n"
        "mov $0x5555, %%rdx\n mov $0x6666, %%r8\n mov $0x7777, %%r9\n mov $0x8888, %%r10\n"
        "mov $0x9999, %%r12\n mov $0xaaaa, %%r13\n mov $0xbbbb, %%r14\n mov $0xcccc, %%r15\n"
        "push %%rdi\n mov $0x3333, %%rdi\n"
        "mov $39, %%eax\n syscall\n"
        "mov %%rdi, %%rax\n pop %%rdi\n"
        "mov %%rbx, 0(%%rdi)\n mov %%rbp, 8(%%rdi)\n mov %%rax, 16(%%rdi)\n mov %%rsi, 24(%%rdi)\n"
        "mov %%rdx, 32(%%rdi)\n mov %%r8, 40(%%rdi)\n mov %%r9, 48(%%rdi)\n mov %%r10, 56(%%rdi)\n"
        "mov %%r12, 64(%%rdi)\n mov %%r13, 72(%%rdi)\n mov %%r14, 80(%%rdi)\n mov %%r15, 88(%%rdi)\n"
        "pop %%rbp\n"
        : : "D"(out) : "rax", "rbx", "rcx", "rdx", "rsi", "r8", "r9", "r10", "r11", "r12", "r13",
          "r14", "r15", "memory");
    static const unsigned long want[12] = { 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666,
                                            0x7777, 0x8888, 0x9999, 0xaaaa, 0xbbbb, 0xcccc };
    for (int i = 0; i < 12; i++) if (out[i] != want[i]) { tprintf("  reg %d: %lx\n", i, out[i]); return 0; }
    return 1;
}

int main(int argc, char **argv, char **envp) {
    (void)argc; (void)envp;
    tprintf("hello from user mode: %s, pid %ld, ppid %ld\n", argv[0], t_getpid(), t_getppid());
    CHECK(t_getpid() > 1);
    CHECKEQ(t_getppid(), 1);
    CHECKEQ(sc0(SYS_gettid), t_getpid());
    CHECKEQ(sc0(SYS_getuid), 0);
    CHECKEQ(sc0(SYS_geteuid), 0);
    char uts[6 * 65];
    CHECKEQ(sc1(SYS_uname, uts), 0);
    CHECK(!strcmp(uts, "kern36"));
    CHECK(!strcmp(uts + 4 * 65, "x86_64"));
    CHECKEQ(sc1(SYS_uname, 0), -EFAULT);
    CHECKEQ(sc1(SYS_uname, 0xffff800000000000UL), -EFAULT);
    /* sethostname (root): the new name shows in uname's nodename; bad length and pointer fail */
    CHECK(!strcmp(uts + 65, "kern36"));
    CHECKEQ(sc2(SYS_sethostname, "k36-test", 8), 0);
    CHECKEQ(sc1(SYS_uname, uts), 0);
    CHECK(!strcmp(uts + 65, "k36-test"));
    CHECKEQ(sc2(SYS_sethostname, "k36-testXXX", 8), 0);     /* not NUL-terminated: only len bytes */
    CHECKEQ(sc2(SYS_sethostname, "x", 65), -EINVAL);
    CHECKEQ(sc2(SYS_sethostname, "x", -1), -EINVAL);
    CHECKEQ(sc2(SYS_sethostname, 0, 3), -EFAULT);
    CHECKEQ(sc1(SYS_uname, uts), 0);
    CHECK(!strcmp(uts + 65, "k36-test"));                   /* failed calls changed nothing */
    CHECKEQ(sc2(SYS_sethostname, "kern36", 6), 0);
    CHECKEQ(sc1(SYS_uname, uts), 0);
    CHECK(!strcmp(uts + 65, "kern36"));
    CHECKEQ(sc0(12345), -ENOSYS);
    CHECK(regs_preserved());
    /* RCX/R11 = RIP/RFLAGS after syscall, as on Linux */
    unsigned long rcx, r11;
    __asm__ volatile("mov $39, %%eax\n syscall\n mov %%rcx, %0\n mov %%r11, %1" : "=r"(rcx), "=r"(r11) : : "rax", "rcx", "r11", "memory");
    CHECK(rcx > 0x400000 && rcx < 0x800000);
    CHECK(r11 & 0x200);
    /* set_tid_address returns the tid */
    CHECKEQ(sc1(SYS_set_tid_address, 0), t_getpid());
    /* setuid as root changes the ids; back to 0 */
    CHECKEQ(sc1(SYS_setuid, 0), 0);
    return t_failures ? 1 : 0;
}
#endif
