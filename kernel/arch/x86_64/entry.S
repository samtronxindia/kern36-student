/* Kernel entry point. See include/bootinfo.h for the machine state on entry.
 * RDI = struct boot_info * and is preserved into kmain. */
    .section .text.entry, "ax"
    .global kernel_entry
    .type kernel_entry, @function
kernel_entry:
    cli
    cld
    leaq boot_stack_top(%rip), %rsp
    xorl %ebp, %ebp
    call kmain
1:  cli
    hlt
    jmp 1b
    .size kernel_entry, . - kernel_entry

/* The boot stack is page aligned and preceded by a guard page that vmm_init leaves
 * unmapped, so an overflow faults (#PF -> #DF on its IST stack) instead of silently
 * corrupting .bss. */
    .section .bss
    .align 4096
    .global boot_stack_guard, boot_stack_top
boot_stack_guard:
    .skip 4096
boot_stack:
    .skip 65536
boot_stack_top:
    .section .note.GNU-stack, "", @progbits
