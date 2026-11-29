/* sigsetjmp/siglongjmp: setjmp plus the signal mask. sigsetjmp must be a macro-free
 * returns_twice function, so it is written as a tail call into setjmp after saving the
 * mask; that works because setjmp records our caller's frame, not ours. */
#include <setjmp.h>
#include <signal.h>

__asm__(".text\n"
        ".globl sigsetjmp\n"
        ".type sigsetjmp, @function\n"
        "sigsetjmp:\n"
        "    movq %rsi, 64(%rdi)\n"        /* savemask flag -> env[8] */
        "    test %esi, %esi\n"
        "    jz 1f\n"
        "    push %rdi\n"
        "    lea 72(%rdi), %rdx\n"         /* old mask -> env[9] */
        "    xor %esi, %esi\n"
        "    mov $0, %edi\n"               /* SIG_BLOCK with an empty set: just read */
        "    call sigprocmask\n"
        "    pop %rdi\n"
        "1:  jmp setjmp\n"
        ".size sigsetjmp, . - sigsetjmp\n");

void siglongjmp(sigjmp_buf env, int val) {
    if (env[8]) sigprocmask(SIG_SETMASK, (sigset_t *)&env[9], 0);
    longjmp(env, val);
}
