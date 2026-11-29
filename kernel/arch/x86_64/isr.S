/* Interrupt entry stubs and segment reload helper.
 *
 * Each of the 256 stubs is exactly 16 bytes apart starting at isr_stub_table (enforced
 * with .org, which fails to assemble if a stub grows past its slot), so cpu.c computes
 * gate addresses as isr_stub_table + 16 * vector.
 *
 * A stub pushes a dummy error code when the CPU does not push one (Intel SDM Vol. 3A
 * 6.13 / Table 6-1: #DF(8) #TS(10) #NP(11) #SS(12) #GP(13) #PF(14) #AC(17) #CP(21)
 * #VC(29) #SX(30) push one), then the vector number, then jumps to isr_common, which
 * pushes the GPRs so the stack matches struct interrupt_frame (kernel/irq.h). */

    .section .text
    .align 16
    .global isr_stub_table
isr_stub_table:
    .set vec, 0
    .rept 256
    .org isr_stub_table + vec * 16, 0xcc
    .if (vec == 8) || (vec == 10) || (vec == 11) || (vec == 12) || (vec == 13) || (vec == 14) || (vec == 17) || (vec == 21) || (vec == 29) || (vec == 30)
    .else
    pushq $0
    .endif
    pushq $vec
    jmp isr_common
    .set vec, vec + 1
    .endr
    .org isr_stub_table + 256 * 16, 0xcc

    .type isr_common, @function
isr_common:
    /* Push order is the reverse of the struct: rax first, r15 last (lowest address). */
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
    /* In 64-bit mode the CPU aligns RSP to 16 before pushing the frame (SDM 6.14.2) and we
     * pushed 22 qwords, so RSP is already 16-aligned; re-align anyway in case a future
     * entry path differs. RBX is callee-saved, so it survives the call. */
    movq %rsp, %rbx
    andq $-16, %rsp
    call interrupt_dispatch
    movq %rbx, %rsp
    /* Interrupted user mode? Then leave through ret_to_user (uentry.S), which runs the
     * return-to-user work: preemption at the end of a time slice and signal delivery.
     * RSP is the frame, at the top of the process's kernel stack. */
    testb $3, 144(%rsp)         /* frame->cs: RPL 3 = user */
    jnz ret_to_user
    /* Kernel mode: a preemptible kernel thread may be switched out here (EOI was sent). */
    movq %rsp, %rdi
    call kernel_return_work
    movq %rbx, %rsp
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
    addq $16, %rsp /* vector + error code */
    iretq
    .size isr_common, . - isr_common

/* void gdt_reload_segments(uint16_t cs, uint16_t ds)
 * CS can only be reloaded by a far transfer; use a far return (lretq pops RIP then CS).
 * FS/GS get the null selector (their bases are set via MSRs when needed). */
    .global gdt_reload_segments
    .type gdt_reload_segments, @function
gdt_reload_segments:
    movw %si, %ds
    movw %si, %es
    movw %si, %ss
    xorl %eax, %eax
    movw %ax, %fs
    movw %ax, %gs
    movzwq %di, %rdi
    popq %rax          /* return address */
    pushq %rdi         /* new CS */
    pushq %rax         /* return RIP */
    lretq
    .size gdt_reload_segments, . - gdt_reload_segments

    .section .note.GNU-stack, "", @progbits
