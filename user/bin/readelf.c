/* readelf - show the headers, segments, sections and symbols of an ELF64 file.
 *   readelf [-h] [-l] [-S] [-s] [-d] [-a] [-W] FILE...
 * -h  the ELF file header             -l  the program headers (segments) and what kern36's
 * -S  the section headers                 execve does with them (kernel/proc/exec.c)
 * -s  the symbol tables (.symtab, .dynsym)   -d  the dynamic section, if any
 * -a  all of the above                -W  accepted and ignored (output is always wide)
 * Only 64-bit little-endian files are decoded (that is what kern36 runs). The sections
 * are what the LINKER works with; the segments (program headers) are what the KERNEL
 * works with when it loads a program: exec never looks at a section. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <err.h>
#include "elfread.h"

#define PAGE 4096ULL

static int o_h, o_l, o_S, o_s, o_d;

static void header(const struct elf_file *ef) {
    const Elf64_Ehdr *e = ef->eh;
    printf("ELF Header:\n  Magic:  ");
    for (int i = 0; i < 16; i++) printf(" %02x", e->e_ident[i]);
    printf("\n");
    printf("  %-34s %s\n", "Class:", "ELF64");
    printf("  %-34s %s\n", "Data:", "2's complement, little endian");
    printf("  %-34s %u%s\n", "Version:", e->e_ident[EI_VERSION], e->e_ident[EI_VERSION] == 1 ? " (current)" : "");
    printf("  %-34s %s\n", "OS/ABI:", e->e_ident[EI_OSABI] == 0 ? "System V" : e->e_ident[EI_OSABI] == 3 ? "GNU/Linux" : "other");
    printf("  %-34s %s\n", "Type:", elf_type_name(e->e_type));
    printf("  %-34s %s\n", "Machine:", elf_machine_name(e->e_machine));
    printf("  %-34s 0x%x\n", "Version:", e->e_version);
    printf("  %-34s 0x%llx\n", "Entry point address:", (unsigned long long)e->e_entry);
    printf("  %-34s %llu (bytes into file)\n", "Start of program headers:", (unsigned long long)e->e_phoff);
    printf("  %-34s %llu (bytes into file)\n", "Start of section headers:", (unsigned long long)e->e_shoff);
    printf("  %-34s 0x%x\n", "Flags:", e->e_flags);
    printf("  %-34s %u (bytes)\n", "Size of this header:", e->e_ehsize);
    printf("  %-34s %u (bytes)\n", "Size of program headers:", e->e_phentsize);
    printf("  %-34s %u\n", "Number of program headers:", e->e_phnum);
    printf("  %-34s %u (bytes)\n", "Size of section headers:", e->e_shentsize);
    printf("  %-34s %u\n", "Number of section headers:", e->e_shnum);
    printf("  %-34s %u\n", "Section header string table index:", e->e_shstrndx);
}

static void flagstr(uint32_t f, char *b) {
    b[0] = f & PF_R ? 'R' : ' ';
    b[1] = f & PF_W ? 'W' : ' ';
    b[2] = f & PF_X ? 'E' : ' ';
    b[3] = 0;
}

/* What load_elf() in kernel/proc/exec.c checks and does, applied to this file. */
static void kern36_loader(const struct elf_file *ef) {
    const Elf64_Ehdr *e = ef->eh;
    printf("\nWhat kern36's execve does with this file (load_elf in kernel/proc/exec.c):\n");
    const char *why = NULL;
    if (e->e_machine != EM_X86_64) why = "not an x86-64 program";
    else if (e->e_type == ET_DYN) why = "position-independent (ET_DYN) files are refused";
    else if (e->e_type != ET_EXEC) why = "not an executable (ET_EXEC)";
    else if (!e->e_phnum) why = "no program headers";
    for (unsigned i = 0; !why && i < e->e_phnum; i++)
        if (ef->ph[i].p_type == PT_INTERP) why = "it asks for a program interpreter (PT_INTERP): dynamically linked";
    if (why) { printf("  refused with ENOEXEC: %s\n", why); return; }
    int stack_x = 1, entry_ok = 0;
    uint64_t hi = 0;
    for (unsigned i = 0; i < e->e_phnum; i++) {
        const Elf64_Phdr *p = &ef->ph[i];
        if (p->p_type == PT_GNU_STACK) stack_x = (p->p_flags & PF_X) != 0;
        if (p->p_type != PT_LOAD || p->p_memsz == 0) continue;
        uint64_t start = p->p_vaddr & ~(PAGE - 1), end = (p->p_vaddr + p->p_memsz + PAGE - 1) & ~(PAGE - 1);
        char fl[4];
        flagstr(p->p_flags, fl);
        printf("  map 0x%llx-0x%llx (%llu pages) %s: copy 0x%llx bytes from file offset 0x%llx to 0x%llx",
               (unsigned long long)start, (unsigned long long)end, (unsigned long long)((end - start) / PAGE), fl,
               (unsigned long long)p->p_filesz, (unsigned long long)p->p_offset, (unsigned long long)p->p_vaddr);
        if (p->p_memsz > p->p_filesz)
            printf(",\n      then 0x%llx bytes of zeros (.bss) up to 0x%llx",
                   (unsigned long long)(p->p_memsz - p->p_filesz), (unsigned long long)(p->p_vaddr + p->p_memsz));
        printf("\n");
        if (p->p_vaddr + p->p_memsz > hi) hi = p->p_vaddr + p->p_memsz;
        if ((p->p_flags & PF_X) && e->e_entry >= p->p_vaddr && e->e_entry < p->p_vaddr + p->p_memsz) entry_ok = 1;
    }
    if (!hi) { printf("  refused with ENOEXEC: no PT_LOAD segments\n"); return; }
    if (!entry_ok) { printf("  refused with ENOEXEC: the entry point is not in an executable segment\n"); return; }
    printf("  heap (brk) starts at 0x%llx, the first page boundary after the last segment\n",
           (unsigned long long)((hi + PAGE - 1) & ~(PAGE - 1)));
    printf("  user stack is %s (PT_GNU_STACK)\n", stack_x ? "executable" : "not executable");
    printf("  then it builds the start-up stack (argc, argv, envp, auxv) and jumps to 0x%llx\n",
           (unsigned long long)e->e_entry);
}

static void segments(const struct elf_file *ef) {
    const Elf64_Ehdr *e = ef->eh;
    if (!e->e_phnum) { printf("\nThere are no program headers in this file.\n"); return; }
    printf("\nElf file type is %s\nEntry point 0x%llx\nThere are %u program headers, starting at offset %llu\n",
           elf_type_name(e->e_type), (unsigned long long)e->e_entry, e->e_phnum, (unsigned long long)e->e_phoff);
    printf("\nProgram Headers:\n");
    printf("  Type           Offset   VirtAddr           PhysAddr           FileSiz  MemSiz   Flg Align\n");
    for (unsigned i = 0; i < e->e_phnum; i++) {
        const Elf64_Phdr *p = &ef->ph[i];
        char fl[4];
        flagstr(p->p_flags, fl);
        const char *t = elf_ptype_name(p->p_type);
        char tb[16];
        if (*t == '?') { snprintf(tb, sizeof tb, "0x%x", p->p_type); t = tb; }
        printf("  %-14s 0x%06llx 0x%016llx 0x%016llx 0x%06llx 0x%06llx %s 0x%llx\n", t,
               (unsigned long long)p->p_offset, (unsigned long long)p->p_vaddr, (unsigned long long)p->p_paddr,
               (unsigned long long)p->p_filesz, (unsigned long long)p->p_memsz, fl, (unsigned long long)p->p_align);
        if (p->p_type == PT_INTERP && p->p_offset < ef->size && p->p_filesz <= ef->size - p->p_offset)
            printf("      [Requesting program interpreter: %.*s]\n", (int)p->p_filesz, (const char *)ef->data + p->p_offset);
    }
    if (ef->sh && e->e_shnum) {
        printf("\n Section to Segment mapping:\n  Segment Sections...\n");
        for (unsigned i = 0; i < e->e_phnum; i++) {
            const Elf64_Phdr *p = &ef->ph[i];
            printf("   %02u    ", i);
            for (unsigned k = 1; k < e->e_shnum; k++) {
                const Elf64_Shdr *s = &ef->sh[k];
                if (!(s->sh_flags & SHF_ALLOC) || s->sh_size == 0) continue;
                if (s->sh_addr >= p->p_vaddr && s->sh_addr + s->sh_size <= p->p_vaddr + p->p_memsz &&
                    (s->sh_type == SHT_NOBITS || s->sh_offset >= p->p_offset))
                    printf(" %s", elf_section_name(ef, s));
            }
            printf("\n");
        }
    }
    kern36_loader(ef);
}

static void sections(const struct elf_file *ef) {
    const Elf64_Ehdr *e = ef->eh;
    if (!e->e_shnum) { printf("\nThere are no sections in this file.\n"); return; }
    printf("\nThere are %u section headers, starting at offset 0x%llx:\n\nSection Headers:\n", e->e_shnum,
           (unsigned long long)e->e_shoff);
    printf("  [Nr] Name              Type            Address          Off      Size     ES Flg Lk Inf Al\n");
    for (unsigned i = 0; i < e->e_shnum; i++) {
        const Elf64_Shdr *s = &ef->sh[i];
        char fl[12];
        int n = 0;
        if (s->sh_flags & SHF_WRITE) fl[n++] = 'W';
        if (s->sh_flags & SHF_ALLOC) fl[n++] = 'A';
        if (s->sh_flags & SHF_EXECINSTR) fl[n++] = 'X';
        if (s->sh_flags & SHF_MERGE) fl[n++] = 'M';
        if (s->sh_flags & SHF_STRINGS) fl[n++] = 'S';
        if (s->sh_flags & SHF_INFO_LINK) fl[n++] = 'I';
        if (s->sh_flags & SHF_GROUP) fl[n++] = 'G';
        if (s->sh_flags & SHF_TLS) fl[n++] = 'T';
        fl[n] = 0;
        const char *t = elf_shtype_name(s->sh_type);
        char tb[16];
        if (*t == '?') { snprintf(tb, sizeof tb, "0x%x", s->sh_type); t = tb; }
        printf("  [%2u] %-17.17s %-15s %016llx %08llx %08llx %02llx %3s %2u %3u %2llu\n", i, elf_section_name(ef, s), t,
               (unsigned long long)s->sh_addr, (unsigned long long)s->sh_offset, (unsigned long long)s->sh_size,
               (unsigned long long)s->sh_entsize, fl, s->sh_link, s->sh_info, (unsigned long long)s->sh_addralign);
    }
    printf("Key to Flags:\n  W (write), A (alloc: in memory when the program runs), X (execute), M (merge),\n"
           "  S (strings), I (info), G (group), T (TLS)\n");
}

static const char *sym_type(unsigned t) {
    static const char *n[] = { "NOTYPE", "OBJECT", "FUNC", "SECTION", "FILE", "COMMON", "TLS" };
    return t < 7 ? n[t] : "OTHER";
}
static const char *sym_bind(unsigned b) { return b == STB_LOCAL ? "LOCAL" : b == STB_GLOBAL ? "GLOBAL" : b == STB_WEAK ? "WEAK" : "OTHER"; }
static const char *sym_vis(unsigned v) {
    static const char *n[] = { "DEFAULT", "INTERNAL", "HIDDEN", "PROTECTED" };
    return n[v & 3];
}

static void symbols(const struct elf_file *ef) {
    const Elf64_Ehdr *e = ef->eh;
    int found = 0;
    for (unsigned i = 0; ef->sh && i < e->e_shnum; i++) {
        const Elf64_Shdr *s = &ef->sh[i];
        if (s->sh_type != SHT_SYMTAB && s->sh_type != SHT_DYNSYM) continue;
        found = 1;
        if (s->sh_entsize != sizeof(Elf64_Sym) || s->sh_offset > ef->size || s->sh_size > ef->size - s->sh_offset ||
            s->sh_offset % 8) {
            printf("\nSymbol table '%s' is damaged (outside the file or wrong entry size)\n", elf_section_name(ef, s));
            continue;
        }
        size_t n = s->sh_size / sizeof(Elf64_Sym);
        const Elf64_Sym *sym = (const Elf64_Sym *)(ef->data + s->sh_offset);
        printf("\nSymbol table '%s' contains %zu entries:\n", elf_section_name(ef, s), n);
        printf("   Num:    Value          Size Type    Bind   Vis      Ndx Name\n");
        for (size_t k = 0; k < n; k++) {
            const Elf64_Sym *y = &sym[k];
            char ndx[8];
            if (y->st_shndx == SHN_UNDEF) snprintf(ndx, sizeof ndx, "UND");
            else if (y->st_shndx == SHN_ABS) snprintf(ndx, sizeof ndx, "ABS");
            else if (y->st_shndx == SHN_COMMON) snprintf(ndx, sizeof ndx, "COM");
            else snprintf(ndx, sizeof ndx, "%u", y->st_shndx);
            const char *name = elf_string(ef, s->sh_link, y->st_name);
            if (ELF64_ST_TYPE(y->st_info) == STT_SECTION && !*name && y->st_shndx < e->e_shnum && y->st_shndx)
                name = elf_section_name(ef, &ef->sh[y->st_shndx]);
            printf("%6zu: %016llx %5llu %-7s %-6s %-8s %3s %s\n", k, (unsigned long long)y->st_value,
                   (unsigned long long)y->st_size, sym_type(ELF64_ST_TYPE(y->st_info)), sym_bind(ELF64_ST_BIND(y->st_info)),
                   sym_vis(y->st_other), ndx, name);
        }
    }
    if (!found) printf("\nNo symbol table in this file (it was stripped: strip removes .symtab and .strtab).\n");
}

static void dynamic(const struct elf_file *ef) {
    const Elf64_Dyn *dyn;
    size_t n, strsz;
    const char *str;
    if (!elf_dynamic(ef, &dyn, &n, &str, &strsz)) { printf("\nThere is no dynamic section in this file.\n"); return; }
    printf("\nDynamic section contains %zu entries:\n  Tag                Value\n", n);
    for (size_t i = 0; i < n; i++) {
        const Elf64_Dyn *d = &dyn[i];
        const char *tag = d->d_tag == DT_NEEDED ? "(NEEDED)" : d->d_tag == DT_SONAME ? "(SONAME)" :
                          d->d_tag == DT_RPATH ? "(RPATH)" : d->d_tag == DT_RUNPATH ? "(RUNPATH)" :
                          d->d_tag == DT_STRTAB ? "(STRTAB)" : d->d_tag == DT_STRSZ ? "(STRSZ)" :
                          d->d_tag == DT_NULL ? "(NULL)" : NULL;
        if (tag) printf("  %-18s ", tag);
        else printf("  0x%016llx ", (unsigned long long)d->d_tag);
        int s = d->d_tag == DT_NEEDED || d->d_tag == DT_SONAME || d->d_tag == DT_RPATH || d->d_tag == DT_RUNPATH;
        if (s && str && d->d_val < strsz && memchr(str + d->d_val, 0, strsz - d->d_val)) printf("[%s]\n", str + d->d_val);
        else printf("0x%llx\n", (unsigned long long)d->d_val);
        if (d->d_tag == DT_NULL) break;
    }
}

static void usage(FILE *f) {
    fprintf(f, "usage: readelf [-h] [-l] [-S] [-s] [-d] [-a] [-W] FILE...\n"
               "  -h file header  -l program headers  -S sections  -s symbols  -d dynamic  -a all\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--help")) { usage(stdout); return 0; }
    int c;
    while ((c = getopt(argc, argv, "hlSsdaW")) != -1) {
        switch (c) {
        case 'h': o_h = 1; break;
        case 'l': o_l = 1; break;
        case 'S': o_S = 1; break;
        case 's': o_s = 1; break;
        case 'd': o_d = 1; break;
        case 'a': o_h = o_l = o_S = o_s = o_d = 1; break;
        case 'W': break;
        default: usage(stderr); return 2;
        }
    }
    if (optind >= argc || !(o_h | o_l | o_S | o_s | o_d)) { usage(stderr); return 2; }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        struct elf_file ef;
        char emsg[160];
        int r = elf_open(argv[i], &ef, emsg, sizeof emsg);
        if (argc - optind > 1) printf("\nFile: %s\n", argv[i]);
        if (r == 2) warnx("%s: not an ELF file (it does not start with 0x7f 'E' 'L' 'F')", argv[i]);
        else if (r == 1) warnx("%s: only 64-bit little-endian ELF files are supported", argv[i]);
        else if (r < 0) warnx("%s: %s", argv[i], emsg);
        if (r != 0) { status = 1; elf_close(&ef); continue; }
        if (o_h) header(&ef);
        if (o_S) sections(&ef);
        if (o_l) segments(&ef);
        if (o_d) dynamic(&ef);
        if (o_s) symbols(&ef);
        elf_close(&ef);
    }
    return status;
}
