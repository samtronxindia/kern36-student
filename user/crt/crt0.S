/* crt0.S - program entry point for kern36 (and Linux) static executables.
 *
 * The kernel's exec jumps here with an empty register state and RSP pointing at the
 * System V start-up stack:
 *     RSP ->  argc
 *             argv[0] ... argv[argc-1], NULL
 *             envp[0] ... NULL
 *             auxv pairs (AT_PAGESZ, AT_RANDOM, ..., AT_NULL)
 *             (strings live above)
 * We pass that stack pointer to __libc_start (libc/start.c), which builds argc/argv/environ,
 * runs main and calls exit(). RBP is zeroed to mark the outermost frame for debuggers, and
 * RSP is aligned to 16 bytes as the ABI requires at a call. */
    .text
    .globl _start
    .type _start, @function
_start:
    xor %ebp, %ebp
    mov %rsp, %rdi          /* first argument: pointer to argc */
    and $-16, %rsp
    call __libc_start       /* never returns */
    hlt
    .size _start, . - _start
    .section .note.GNU-stack, "", @progbits
