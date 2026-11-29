/* elfread.h - read ELF files for file(1), ldd(1) and readelf(1) (libk36util.a).
 * Our own definitions (the kern36 C library has no <elf.h>); field names follow the
 * System V gABI and the x86-64 psABI, which are the documents to read for their meaning.
 * Only 64-bit little-endian files are parsed beyond the identification bytes. */
#ifndef K36_ELFREAD_H
#define K36_ELFREAD_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;
typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64_Phdr;
typedef struct {
    uint32_t sh_name, sh_type;
    uint64_t sh_flags, sh_addr, sh_offset, sh_size;
    uint32_t sh_link, sh_info;
    uint64_t sh_addralign, sh_entsize;
} Elf64_Shdr;
typedef struct {
    uint32_t st_name;
    unsigned char st_info, st_other;
    uint16_t st_shndx;
    uint64_t st_value, st_size;
} Elf64_Sym;
typedef struct { int64_t d_tag; uint64_t d_val; } Elf64_Dyn;

/* e_ident */
#define EI_CLASS 4
#define EI_DATA 5
#define EI_VERSION 6
#define EI_OSABI 7
#define ELFCLASS32 1
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define ELFDATA2MSB 2
/* e_type */
#define ET_NONE 0
#define ET_REL 1
#define ET_EXEC 2
#define ET_DYN 3
#define ET_CORE 4
/* e_machine (a few) */
#define EM_386 3
#define EM_ARM 40
#define EM_X86_64 62
#define EM_AARCH64 183
#define EM_RISCV 243
/* p_type */
#define PT_NULL 0
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define PT_NOTE 4
#define PT_SHLIB 5
#define PT_PHDR 6
#define PT_TLS 7
#define PT_GNU_EH_FRAME 0x6474e550
#define PT_GNU_STACK 0x6474e551
#define PT_GNU_RELRO 0x6474e552
#define PT_GNU_PROPERTY 0x6474e553
#define PF_X 1
#define PF_W 2
#define PF_R 4
/* sh_type */
#define SHT_NULL 0
#define SHT_PROGBITS 1
#define SHT_SYMTAB 2
#define SHT_STRTAB 3
#define SHT_RELA 4
#define SHT_HASH 5
#define SHT_DYNAMIC 6
#define SHT_NOTE 7
#define SHT_NOBITS 8
#define SHT_REL 9
#define SHT_DYNSYM 11
#define SHT_INIT_ARRAY 14
#define SHT_FINI_ARRAY 15
#define SHT_PREINIT_ARRAY 16
#define SHT_GROUP 17
#define SHT_GNU_HASH 0x6ffffff6
#define SHT_X86_64_UNWIND 0x70000001
#define SHF_WRITE 0x1
#define SHF_ALLOC 0x2
#define SHF_EXECINSTR 0x4
#define SHF_MERGE 0x10
#define SHF_STRINGS 0x20
#define SHF_INFO_LINK 0x40
#define SHF_GROUP 0x200
#define SHF_TLS 0x400
#define SHN_UNDEF 0
#define SHN_ABS 0xfff1
#define SHN_COMMON 0xfff2
/* symbols */
#define ELF64_ST_BIND(i) ((i) >> 4)
#define ELF64_ST_TYPE(i) ((i) & 0xf)
#define STB_LOCAL 0
#define STB_GLOBAL 1
#define STB_WEAK 2
#define STT_NOTYPE 0
#define STT_OBJECT 1
#define STT_FUNC 2
#define STT_SECTION 3
#define STT_FILE 4
#define STT_TLS 6
/* d_tag */
#define DT_NULL 0
#define DT_NEEDED 1
#define DT_STRTAB 5
#define DT_STRSZ 10
#define DT_SONAME 14
#define DT_RPATH 15
#define DT_RUNPATH 29

/* A whole ELF file read into memory and checked: every header table, section and string
 * table referenced below lies inside the file. */
struct elf_file {
    unsigned char *data;
    size_t size;
    int cls, le;                   /* ELFCLASS32/64; 1 if little-endian */
    const Elf64_Ehdr *eh;          /* NULL unless 64-bit little-endian */
    const Elf64_Phdr *ph;          /* NULL if e_phnum == 0 */
    const Elf64_Shdr *sh;          /* NULL if e_shnum == 0 */
    const char *shstr;             /* section-name string table, or NULL */
    size_t shstrsz;
};

/* Read path (at most 256 MiB). Returns 0 (an ELF64 little-endian file, all tables checked),
 * 1 (an ELF file this code does not parse further: ef->cls and ef->le are set),
 * 2 (not an ELF file), or -1 (could not read it, or a corrupt ELF64 file; message in err). */
int elf_open(const char *path, struct elf_file *ef, char *err, size_t errlen);
void elf_close(struct elf_file *ef);
/* Name of a section (empty string if unknown). */
const char *elf_section_name(const struct elf_file *ef, const Elf64_Shdr *s);
/* String at offset off of the string-table section number strndx ("" if out of range). */
const char *elf_string(const struct elf_file *ef, unsigned strndx, uint64_t off);
/* File offset of virtual address va via the PT_LOAD segments; -1 if not in the file. */
long long elf_vaddr_to_offset(const struct elf_file *ef, uint64_t va);
/* The dynamic table (PT_DYNAMIC) and its string table: fills *dyn, *ndyn, *str, *strsz and
 * returns 1, or returns 0 if the file has no dynamic table. */
int elf_dynamic(const struct elf_file *ef, const Elf64_Dyn **dyn, size_t *ndyn, const char **str,
                size_t *strsz);
/* Short names for headers: "EXEC (Executable file)", "Advanced Micro Devices X86-64", ... */
const char *elf_type_name(unsigned type);
const char *elf_machine_name(unsigned machine);
const char *elf_ptype_name(uint32_t type);
const char *elf_shtype_name(uint32_t type);
#endif
