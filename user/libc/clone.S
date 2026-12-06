/* clone.S - the two pieces of thread management that cannot be written in C.
 *
 * int __clone(int (*fn)(void *), void *stack, int flags, void *arg,
 *             int *ptid, void *tls, int *ctid)
 *   System V arguments: rdi=fn rsi=stack rdx=flags rcx=arg r8=ptid r9=tls 8(%rsp)=ctid.
 *   Linux x86-64 clone(flags, newsp, parent_tid, child_tid, tls) takes them in
 *   rdi, rsi, rdx, r10, r8. The new thread returns from the same `syscall` instruction as
 *   the caller, with RAX = 0 and RSP = stack; everything else is the caller's registers, so
 *   fn travels in r9 (the kernel preserves it) and arg on the new stack. It must not return
 *   into this function's caller (that frame belongs to the parent): it calls fn and then
 *   exit(2) with fn's result. The parent gets the new thread's id (or -errno).
 *
 * _Noreturn void __unmapself(void *base, size_t size)
 *   A detached thread frees its own stack: munmap, then exit, touching no memory between
 *   the two (the stack is gone). */
    .text
    .globl __clone
    .type __clone, @function
__clone:
    mov %rdi, %r11          /* fn */
    mov %rdx, %rdi          /* flags */
    mov %r8, %rdx           /* parent_tid */
    mov %r9, %r8            /* tls */
    mov 8(%rsp), %r10       /* child_tid */
    mov %r11, %r9           /* fn, for the child */
    and $-16, %rsi          /* the new stack: 16-byte aligned ... */
    sub $8, %rsi
    mov %rcx, (%rsi)        /* ... with arg on top */
    mov $56, %eax           /* SYS_clone */
    syscall
    test %eax, %eax
    jnz 1f
    /* the new thread */
    xor %ebp, %ebp          /* end of the frame-pointer chain for debuggers */
    pop %rdi                /* arg; RSP is now 16-byte aligned for the call */
    call *%r9
    mov %eax, %edi
    mov $60, %eax           /* SYS_exit: fn returned (pthread_exit never does) */
    syscall
    hlt
1:  ret                     /* the parent: the new thread's id, or -errno */
    .size __clone, .-__clone

    .globl __unmapself
    .type __unmapself, @function
__unmapself:
    mov $11, %eax           /* SYS_munmap(base, size): rdi, rsi already */
    syscall
    xor %edi, %edi
    mov $60, %eax           /* SYS_exit(0) */
    syscall
    hlt
    .size __unmapself, .-__unmapself
    .section .note.GNU-stack,"",@progbits
