/* elfread.c - read and check ELF files (see elfread.h). Shared by file, ldd and readelf.
 * The file is read whole into memory; every offset and size taken from it is checked
 * against the file size before use, so a truncated or hostile file cannot make the tools
 * read outside the buffer. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "elfread.h"

#define ELF_MAX_SIZE (256u << 20)

static int fits(const struct elf_file *ef, uint64_t off, uint64_t len) {
    return off <= ef->size && len <= ef->size - off;
}

int elf_open(const char *path, struct elf_file *ef, char *err, size_t errlen) {
    memset(ef, 0, sizeof *ef);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { snprintf(err, errlen, "%s", strerror(errno)); return -1; }
    struct stat st;
    if (fstat(fd, &st) < 0) { snprintf(err, errlen, "%s", strerror(errno)); close(fd); return -1; }
    if (S_ISDIR(st.st_mode)) { snprintf(err, errlen, "is a directory"); close(fd); return -1; }
    size_t cap = S_ISREG(st.st_mode) && st.st_size > 0 ? (size_t)st.st_size : 65536;
    if (cap > ELF_MAX_SIZE) cap = ELF_MAX_SIZE;
    unsigned char *buf = malloc(cap + 1);
    if (!buf) { snprintf(err, errlen, "out of memory"); close(fd); return -1; }
    size_t n = 0;
    for (;;) {
        if (n == cap) {
            if (cap >= ELF_MAX_SIZE) break;
            unsigned char *nb = realloc(buf, cap * 2 + 1);
            if (!nb) { free(buf); close(fd); snprintf(err, errlen, "out of memory"); return -1; }
            buf = nb;
            cap *= 2;
        }
        ssize_t r = read(fd, buf + n, cap - n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { snprintf(err, errlen, "%s", strerror(errno)); free(buf); close(fd); return -1; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = 0;   /* (the extra byte allocated) so a string table at the very end is terminated */
    ef->data = buf;
    ef->size = n;
    if (n < 16 || memcmp(buf, "\177ELF", 4)) return 2;
    ef->cls = buf[EI_CLASS];
    ef->le = buf[EI_DATA] == ELFDATA2LSB;
    if (ef->cls != ELFCLASS64 || !ef->le) return 1;
    if (n < sizeof(Elf64_Ehdr)) { snprintf(err, errlen, "truncated ELF header"); return -1; }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    ef->eh = eh;
    if (eh->e_phnum) {
        if (eh->e_phentsize != sizeof(Elf64_Phdr) || !fits(ef, eh->e_phoff, (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr)) ||
            eh->e_phoff % 8) {
            snprintf(err, errlen, "program header table is outside the file or malformed");
            return -1;
        }
        ef->ph = (const Elf64_Phdr *)(buf + eh->e_phoff);
    }
    if (eh->e_shnum) {
        if (eh->e_shentsize != sizeof(Elf64_Shdr) || !fits(ef, eh->e_shoff, (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr)) ||
            eh->e_shoff % 8) {
            snprintf(err, errlen, "section header table is outside the file or malformed");
            return -1;
        }
        ef->sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
        if (eh->e_shstrndx && eh->e_shstrndx < eh->e_shnum) {
            const Elf64_Shdr *s = &ef->sh[eh->e_shstrndx];
            if (s->sh_type == SHT_STRTAB && fits(ef, s->sh_offset, s->sh_size)) {
                ef->shstr = (const char *)buf + s->sh_offset;
                ef->shstrsz = s->sh_size;
            }
        }
    }
    return 0;
}

void elf_close(struct elf_file *ef) {
    free(ef->data);
    memset(ef, 0, sizeof *ef);
}

static const char *str_at(const char *tab, size_t size, uint64_t off) {
    if (!tab || off >= size) return "";
    if (!memchr(tab + off, 0, size - off)) return "";   /* unterminated */
    return tab + off;
}

const char *elf_section_name(const struct elf_file *ef, const Elf64_Shdr *s) {
    return str_at(ef->shstr, ef->shstrsz, s->sh_name);
}

const char *elf_string(const struct elf_file *ef, unsigned strndx, uint64_t off) {
    if (!ef->sh || strndx >= ef->eh->e_shnum) return "";
    const Elf64_Shdr *s = &ef->sh[strndx];
    if (s->sh_type != SHT_STRTAB || !fits(ef, s->sh_offset, s->sh_size)) return "";
    return str_at((const char *)ef->data + s->sh_offset, s->sh_size, off);
}

long long elf_vaddr_to_offset(const struct elf_file *ef, uint64_t va) {
    if (!ef->ph) return -1;
    for (unsigned i = 0; i < ef->eh->e_phnum; i++) {
        const Elf64_Phdr *p = &ef->ph[i];
        if (p->p_type == PT_LOAD && va >= p->p_vaddr && va - p->p_vaddr < p->p_filesz)
            return (long long)(p->p_offset + (va - p->p_vaddr));
    }
    return -1;
}

int elf_dynamic(const struct elf_file *ef, const Elf64_Dyn **dyn, size_t *ndyn, const char **str,
                size_t *strsz) {
    if (!ef->eh || !ef->ph) return 0;
    const Elf64_Phdr *dp = NULL;
    for (unsigned i = 0; i < ef->eh->e_phnum; i++) if (ef->ph[i].p_type == PT_DYNAMIC) dp = &ef->ph[i];
    if (!dp || !fits(ef, dp->p_offset, dp->p_filesz) || dp->p_offset % 8) return 0;
    *dyn = (const Elf64_Dyn *)(ef->data + dp->p_offset);
    *ndyn = dp->p_filesz / sizeof(Elf64_Dyn);
    *str = NULL;
    *strsz = 0;
    uint64_t strva = 0, size = 0;
    for (size_t i = 0; i < *ndyn && (*dyn)[i].d_tag != DT_NULL; i++) {
        if ((*dyn)[i].d_tag == DT_STRTAB) strva = (*dyn)[i].d_val;
        if ((*dyn)[i].d_tag == DT_STRSZ) size = (*dyn)[i].d_val;
    }
    long long off = strva ? elf_vaddr_to_offset(ef, strva) : -1;
    if (off >= 0) {
        if (!size || !fits(ef, (uint64_t)off, size)) size = ef->size - (uint64_t)off;
        *str = (const char *)ef->data + off;
        *strsz = size;
    }
    return 1;
}

const char *elf_type_name(unsigned type) {
    switch (type) {
    case ET_NONE: return "NONE (no file type)";
    case ET_REL: return "REL (relocatable object file)";
    case ET_EXEC: return "EXEC (executable file)";
    case ET_DYN: return "DYN (shared object or position-independent executable)";
    case ET_CORE: return "CORE (core dump)";
    default: return "unknown";
    }
}

const char *elf_machine_name(unsigned m) {
    switch (m) {
    case EM_386: return "Intel 80386";
    case EM_ARM: return "ARM";
    case EM_X86_64: return "x86-64";
    case EM_AARCH64: return "AArch64";
    case EM_RISCV: return "RISC-V";
    default: return "unknown machine";
    }
}

const char *elf_ptype_name(uint32_t t) {
    switch (t) {
    case PT_NULL: return "NULL";
    case PT_LOAD: return "LOAD";
    case PT_DYNAMIC: return "DYNAMIC";
    case PT_INTERP: return "INTERP";
    case PT_NOTE: return "NOTE";
    case PT_SHLIB: return "SHLIB";
    case PT_PHDR: return "PHDR";
    case PT_TLS: return "TLS";
    case PT_GNU_EH_FRAME: return "GNU_EH_FRAME";
    case PT_GNU_STACK: return "GNU_STACK";
    case PT_GNU_RELRO: return "GNU_RELRO";
    case PT_GNU_PROPERTY: return "GNU_PROPERTY";
    default: return "?";
    }
}

const char *elf_shtype_name(uint32_t t) {
    switch (t) {
    case SHT_NULL: return "NULL";
    case SHT_PROGBITS: return "PROGBITS";
    case SHT_SYMTAB: return "SYMTAB";
    case SHT_STRTAB: return "STRTAB";
    case SHT_RELA: return "RELA";
    case SHT_HASH: return "HASH";
    case SHT_DYNAMIC: return "DYNAMIC";
    case SHT_NOTE: return "NOTE";
    case SHT_NOBITS: return "NOBITS";
    case SHT_REL: return "REL";
    case SHT_DYNSYM: return "DYNSYM";
    case SHT_INIT_ARRAY: return "INIT_ARRAY";
    case SHT_FINI_ARRAY: return "FINI_ARRAY";
    case SHT_PREINIT_ARRAY: return "PREINIT_ARRAY";
    case SHT_GROUP: return "GROUP";
    case SHT_GNU_HASH: return "GNU_HASH";
    case SHT_X86_64_UNWIND: return "X86_64_UNWIND";
    default: return "?";
    }
}
