/* elf.c - validate and load the kernel ELF64 image (System V gABI + x86-64 psABI).
 *
 * The whole PT_LOAD span [lowest vaddr, highest vaddr+memsz) is placed in ONE physically
 * contiguous, zero-filled allocation, so virt->phys is a constant offset inside the image
 * (convenient for the kernel) and segments that share a page map to the same frame.
 * Zero-filling the span also zeroes .bss (memsz > filesz) and inter-segment padding.
 */
#include "loader.h"

#define EI_NIDENT 16
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define EV_CURRENT 1
#define ET_EXEC 2
#define EM_X86_64 62
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define PF_X 1
#define PF_W 2
#define PF_R 4

typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

_Static_assert(sizeof(Elf64_Ehdr) == 64, "Elf64_Ehdr");
_Static_assert(sizeof(Elf64_Phdr) == 56, "Elf64_Phdr");

/* Upper bound on the loaded image; the kernel lives in the top 2 GiB anyway. */
#define MAX_IMAGE_SPAN (1ULL << 30)

static void get_phdr(const uint8_t *file, const Elf64_Ehdr *eh, unsigned i, Elf64_Phdr *ph) {
    /* memcpy: e_phoff need not be aligned in a hostile/corrupt file. */
    memcpy(ph, file + eh->e_phoff + (uint64_t)i * eh->e_phentsize, sizeof *ph);
}

void elf_load(const uint8_t *file, uint64_t file_size, struct kernel_image *k) {
    Elf64_Ehdr eh;
    memset(k, 0, sizeof *k);

    if (file_size < sizeof eh) fatal(EFI_LOAD_ERROR, "kernel.elf: file too small (%lu bytes)", file_size);
    memcpy(&eh, file, sizeof eh);

    if (memcmp(eh.e_ident, "\x7f" "ELF", 4) != 0)
        fatal(EFI_LOAD_ERROR, "kernel.elf: not an ELF file (bad magic)");
    if (eh.e_ident[4] != ELFCLASS64)
        fatal(EFI_LOAD_ERROR, "kernel.elf: not ELF64 (EI_CLASS=%u)", eh.e_ident[4]);
    if (eh.e_ident[5] != ELFDATA2LSB)
        fatal(EFI_LOAD_ERROR, "kernel.elf: not little-endian (EI_DATA=%u)", eh.e_ident[5]);
    if (eh.e_ident[6] != EV_CURRENT || eh.e_version != EV_CURRENT)
        fatal(EFI_LOAD_ERROR, "kernel.elf: bad ELF version");
    if (eh.e_type != ET_EXEC)
        fatal(EFI_LOAD_ERROR, "kernel.elf: e_type %u is not ET_EXEC (PIE/relocatable kernels are not supported)", eh.e_type);
    if (eh.e_machine != EM_X86_64)
        fatal(EFI_LOAD_ERROR, "kernel.elf: e_machine %u is not x86-64", eh.e_machine);
    if (eh.e_ehsize < sizeof eh)
        fatal(EFI_LOAD_ERROR, "kernel.elf: e_ehsize %u too small", eh.e_ehsize);
    if (eh.e_phentsize != sizeof(Elf64_Phdr))
        fatal(EFI_LOAD_ERROR, "kernel.elf: e_phentsize %u != 56", eh.e_phentsize);
    if (eh.e_phnum == 0 || eh.e_phnum == 0xffff) /* 0xffff = PN_XNUM, not supported */
        fatal(EFI_LOAD_ERROR, "kernel.elf: bad e_phnum %u", eh.e_phnum);
    if (eh.e_phoff > file_size || (uint64_t)eh.e_phnum * eh.e_phentsize > file_size - eh.e_phoff)
        fatal(EFI_LOAD_ERROR, "kernel.elf: program headers outside the file");

    uint64_t lo = UINT64_MAX, hi = 0;
    for (unsigned i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        get_phdr(file, &eh, i, &ph);
        if (ph.p_type == PT_INTERP || ph.p_type == PT_DYNAMIC)
            fatal(EFI_LOAD_ERROR, "kernel.elf: dynamic executables are not supported (phdr %u)", i);
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;

        if (k->nseg >= sizeof k->seg / sizeof k->seg[0])
            fatal(EFI_LOAD_ERROR, "kernel.elf: more than %u PT_LOAD segments", k->nseg);
        if (ph.p_filesz > ph.p_memsz)
            fatal(EFI_LOAD_ERROR, "kernel.elf: segment %u filesz > memsz", i);
        if (ph.p_offset > file_size || ph.p_filesz > file_size - ph.p_offset)
            fatal(EFI_LOAD_ERROR, "kernel.elf: segment %u data outside the file (truncated copy?)", i);
        if (ph.p_vaddr < KERNEL_VIRT_BASE)
            fatal(EFI_LOAD_ERROR, "kernel.elf: segment %u vaddr %lx below KERNEL_VIRT_BASE %lx",
                  i, ph.p_vaddr, KERNEL_VIRT_BASE);
        if (ph.p_memsz > UINT64_MAX - ph.p_vaddr || ALIGN_UP(ph.p_vaddr + ph.p_memsz, PAGE_SIZE) == 0)
            fatal(EFI_LOAD_ERROR, "kernel.elf: segment %u wraps the address space", i);
        if (ph.p_align > 1) {
            if (ph.p_align & (ph.p_align - 1))
                fatal(EFI_LOAD_ERROR, "kernel.elf: segment %u p_align %lx not a power of 2", i, ph.p_align);
            if ((ph.p_vaddr - ph.p_offset) & (ph.p_align - 1))
                fatal(EFI_LOAD_ERROR, "kernel.elf: segment %u vaddr/offset not congruent mod p_align", i);
        }
        /* Byte-level overlap with an earlier segment means a broken link. */
        for (uint32_t j = 0; j < k->nseg; j++) {
            if (ph.p_vaddr < k->seg[j].vaddr + k->seg[j].memsz &&
                k->seg[j].vaddr < ph.p_vaddr + ph.p_memsz)
                fatal(EFI_LOAD_ERROR, "kernel.elf: segments overlap (phdr %u)", i);
        }
        k->seg[k->nseg].vaddr = ph.p_vaddr;
        k->seg[k->nseg].memsz = ph.p_memsz;
        k->seg[k->nseg].flags = ph.p_flags;
        k->nseg++;
        if (ph.p_vaddr < lo) lo = ph.p_vaddr;
        if (ph.p_vaddr + ph.p_memsz > hi) hi = ph.p_vaddr + ph.p_memsz;
    }
    if (k->nseg == 0) fatal(EFI_LOAD_ERROR, "kernel.elf: no PT_LOAD segments");

    k->virt_base = ALIGN_DOWN(lo, PAGE_SIZE);
    k->size = ALIGN_UP(hi, PAGE_SIZE) - k->virt_base;
    if (k->size > MAX_IMAGE_SPAN)
        fatal(EFI_LOAD_ERROR, "kernel.elf: image spans %lu MiB (limit %lu MiB)", k->size >> 20,
              MAX_IMAGE_SPAN >> 20);

    /* The entry point must be inside an executable segment. */
    int entry_ok = 0;
    for (uint32_t j = 0; j < k->nseg; j++)
        if ((k->seg[j].flags & PF_X) && eh.e_entry >= k->seg[j].vaddr &&
            eh.e_entry < k->seg[j].vaddr + k->seg[j].memsz)
            entry_ok = 1;
    if (!entry_ok) fatal(EFI_LOAD_ERROR, "kernel.elf: entry %lx not inside an executable segment", eh.e_entry);
    k->entry = eh.e_entry;

    k->phys_base = alloc_pages(k->size / PAGE_SIZE, BOOT_MEM_KERNEL, "kernel image");
    uint8_t *img = (uint8_t *)(uintptr_t)k->phys_base;
    memset(img, 0, k->size);
    for (unsigned i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        get_phdr(file, &eh, i, &ph);
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        memcpy(img + (ph.p_vaddr - k->virt_base), file + ph.p_offset, ph.p_filesz);
        con_printf("  PT_LOAD %c%c%c vaddr %lx memsz %8lx filesz %8lx -> phys %lx\n",
                   ph.p_flags & PF_R ? 'R' : '-', ph.p_flags & PF_W ? 'W' : '-',
                   ph.p_flags & PF_X ? 'X' : '-', ph.p_vaddr, ph.p_memsz, ph.p_filesz,
                   k->phys_base + (ph.p_vaddr - k->virt_base));
    }
}
