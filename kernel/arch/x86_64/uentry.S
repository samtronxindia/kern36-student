/* User-mode entry and exit, and the kernel context switch.
 *
 * System call entry (Intel SDM Vol. 2B "SYSCALL"; AMD APM Vol. 2 6.1.1). The `syscall`
 * instruction does very little: RCX <- user RIP, R11 <- user RFLAGS, RFLAGS &= ~FMASK
 * (we clear IF, so no interrupt can arrive yet), CS/SS <- the kernel selectors from STAR,
 * RIP <- LSTAR. It does NOT switch stacks: RSP still points into user memory, which we must
 * never trust. With one CPU and interrupts off, a plain global holds the kernel stack top of
 * the current process (syscall_kstack_top, updated on every context switch, the same value
 * as TSS.RSP0), and another global briefly holds the user RSP. No SWAPGS is needed because
 * the kernel never uses GS. (An SMP kernel would keep these in per-CPU data reached
 * through SWAPGS + GS.)
 *
 * We then push exactly what an interrupt from user mode would have pushed (SS, RSP, RFLAGS,
 * CS, RIP, error code, vector) and the general registers, so that a system call, an
 * interrupt and an exception from user mode all leave the same struct interrupt_frame
 * (kernel/irq.h) at the very top of the process's kernel stack, and all return to user mode
 * through ret_to_user with IRETQ. (SYSRET would be faster but faults in kernel mode with the
 * user RSP if RCX is non-canonical; IRETQ has no such trap door.)
 *
 * Frame offsets: r15 0 ... rax 112, vector 120, error 128, rip 136, cs 144, rflags 152,
 * rsp 160, ss 168; size 176 (a multiple of 16, so the frame base is 16-byte aligned). */

#define USER_CS (0x20 | 3)
#define USER_SS (0x18 | 3)

    .section .text

    .global syscall_entry
    .type syscall_entry, @function
syscall_entry:
    movq %rsp, syscall_user_rsp(%rip)
    movq syscall_kstack_top(%rip), %rsp
    pushq $USER_SS
    pushq syscall_user_rsp(%rip)
    pushq %r11                  /* user RFLAGS */
    pushq $USER_CS
    pushq %rcx                  /* user RIP */
    pushq $0                    /* error code */
    pushq $0x100                /* vector: SYSCALL_VECTOR */
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    cld
    movq %rsp, %rdi
    xorl %ebp, %ebp             /* terminate kernel backtraces here */
    call syscall_c              /* enables interrupts while it works; returns with IF=0 */
    /* fall through */

/* Return to user mode. RSP points at the struct interrupt_frame to restore. */
    .global ret_to_user
ret_to_user:
    cli
    movq %rsp, %rdi
    call user_return_work       /* preemption and signal delivery, IF=0 throughout */
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp              /* vector + error code */
    .global user_iret
user_iret:                      /* a fault here is handled by kernel_exception_fixup */
    iretq
    .size syscall_entry, . - syscall_entry

/* void switch_context(uint64_t *save_rsp, uint64_t new_rsp)
 * Save the callee-saved registers (System V ABI: RBX, RBP, R12-R15) on the current kernel
 * stack, store RSP in *save_rsp, load new_rsp and pop the other thread's registers. The
 * `ret` then continues wherever that thread called switch_context (or, for a thread that
 * never ran, at the trampoline its creator stored there). Caller-saved registers need no
 * saving: the C compiler already assumes a call clobbers them. RFLAGS is not switched:
 * every caller has interrupts disabled. */
    .global switch_context
    .type switch_context, @function
switch_context:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
    .size switch_context, . - switch_context

/* First run of a new user process (after fork or for init): RSP = its interrupt_frame. */
    .global user_entry_trampoline
    .type user_entry_trampoline, @function
user_entry_trampoline:
    call sched_finish_switch
    jmp ret_to_user
    .size user_entry_trampoline, . - user_entry_trampoline

/* First run of a kernel thread: R12 = function, R13 = argument. */
    .global kthread_trampoline
    .type kthread_trampoline, @function
kthread_trampoline:
    call sched_finish_switch
    sti
    movq %r13, %rdi
    call *%r12
    call kthread_exit
1:  hlt
    jmp 1b
    .size kthread_trampoline, . - kthread_trampoline

    .section .bss
    .align 8
    .global syscall_kstack_top
syscall_kstack_top: .quad 0
syscall_user_rsp:   .quad 0

    .section .note.GNU-stack, "", @progbits
