/*
 * boot_jump_to_kernel(cr3, stack_top, entry, boot_info_virt) - final hand-off.
 * Called from C with the Microsoft x64 ABI: RCX, RDX, R8, R9.
 *
 * This code runs from the loader image at its physical (firmware identity-mapped)
 * address. The new page tables identity-map all of [0, top), which includes the loader
 * image, so the instruction fetch after `mov %rcx, %cr3` still resolves. EFER.NXE and
 * CR0.WP have already been set by the caller (NXE must be on before a CR3 with NX bits
 * is loaded, SDM 4.1.3 / 4.5).
 */
    .text
    .globl boot_jump_to_kernel
boot_jump_to_kernel:
    cli
    cld
    movq    %rcx, %cr3          /* full TLB flush of non-global entries */
    movq    %rdx, %rsp          /* fresh stack, HHDM address, 16-byte aligned top */
    movq    %r9, %rdi           /* SysV first argument: struct boot_info * (HHDM) */
    xorl    %ebp, %ebp          /* terminate frame-pointer chains */
    pushq   $0                  /* fake return address: (RSP + 8) % 16 == 0 as after CALL */
    jmpq    *%r8
