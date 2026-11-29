/* Higher-half kernel. The bootloader maps each PT_LOAD at its vaddr; physical
 * placement is the bootloader's choice (p_paddr is not meaningful). */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(kernel_entry)

PHDRS {
    text   PT_LOAD FLAGS(5); /* R-X */
    rodata PT_LOAD FLAGS(4); /* R-- */
    data   PT_LOAD FLAGS(6); /* RW- */
}

SECTIONS {
    . = 0xffffffff80000000;
    __kernel_start = .;

    .text : ALIGN(4096) { __text_start = .; *(.text.entry) *(.text .text.*) __text_end = .; } :text

    .rodata : ALIGN(4096) { __rodata_start = .; *(.rodata .rodata.*) __rodata_end = .; } :rodata

    .data : ALIGN(4096) { __data_start = .; *(.data .data.*) __data_end = .; } :data
    .bss : ALIGN(16) { __bss_start = .; *(COMMON) *(.bss .bss.*) __bss_end = .; } :data

    . = ALIGN(4096);
    __kernel_end = .;

    /DISCARD/ : { *(.comment) *(.note .note.*) *(.eh_frame*) }
}
