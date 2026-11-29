/* setjmp.S - save and restore the callee-saved registers (System V AMD64 ABI).
 * jmp_buf: [0] rbx [1] rbp [2] r12 [3] r13 [4] r14 [5] r15 [6] rsp after return [7] rip.
 * sigsetjmp additionally stores a flag at [8] and the signal mask at [9]. */
    .text
    .globl setjmp, _setjmp, longjmp, _longjmp, __sigsetjmp_save
    .type setjmp, @function
setjmp:
_setjmp:
    mov %rbx, 0(%rdi)
    mov %rbp, 8(%rdi)
    mov %r12, 16(%rdi)
    mov %r13, 24(%rdi)
    mov %r14, 32(%rdi)
    mov %r15, 40(%rdi)
    lea 8(%rsp), %rdx       /* the caller's rsp once setjmp has returned */
    mov %rdx, 48(%rdi)
    mov (%rsp), %rdx        /* return address */
    mov %rdx, 56(%rdi)
    xor %eax, %eax
    ret
    .size setjmp, . - setjmp

    .type longjmp, @function
longjmp:
_longjmp:
    mov %esi, %eax
    test %eax, %eax
    jnz 1f
    inc %eax                /* longjmp(env, 0) makes setjmp return 1 */
1:  mov 0(%rdi), %rbx
    mov 8(%rdi), %rbp
    mov 16(%rdi), %r12
    mov 24(%rdi), %r13
    mov 32(%rdi), %r14
    mov 40(%rdi), %r15
    mov 48(%rdi), %rsp
    jmp *56(%rdi)
    .size longjmp, . - longjmp
    .section .note.GNU-stack, "", @progbits
