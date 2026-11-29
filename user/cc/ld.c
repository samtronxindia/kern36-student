/* ld.c - a static linker for x86-64 ELF: relocatable objects and ar archives in, one
 * static non-PIE executable (ET_EXEC) out.
 *
 *  1. Load the inputs in command-line order. An archive is searched when it is reached:
 *     a member is pulled in if it defines a symbol that is still undefined, and the
 *     archive is rescanned until nothing more is pulled (GNU ld semantics).
 *  2. Resolve symbols: strong definitions beat weak ones and COMMON ones, two strong
 *     definitions are an error, undefined weak symbols become 0.
 *  3. Optionally (--gc-sections) keep only the sections reachable through relocations
 *     from the entry point and the init/fini arrays.
 *  4. Lay out three segments at 0x400000: R+X (headers and .text), R (.rodata), RW
 *     (.init_array, .fini_array, .data, .got, .bss). Each starts on a new page.
 *  5. Apply the relocations: R_X86_64_64, PC32, PLT32 (no PLT: a direct call), 32, 32S,
 *     16, 8, PC16, PC8, PC64, and GOTPCREL / GOTPCRELX / REX_GOTPCRELX (relaxed to LEA
 *     when the instruction is a MOV, otherwise through a small .got).
 *  6. Write the ELF header, the program headers, the sections and a symbol table.
 * .eh_frame, .note.*, .comment and debugging sections are discarded. */
#include "cc.h"
#include "elf.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

#define PAGE 4096

enum { OUT_TEXT, OUT_RODATA, OUT_INIT, OUT_FINI, OUT_PREINIT, OUT_DATA, OUT_GOT, OUT_BSS, NOUT };
static const char *out_names[NOUT] = {".text", ".rodata", ".init_array", ".fini_array", ".preinit_array", ".data", ".got", ".bss"};

typedef struct ObjFile ObjFile;
typedef struct GSym GSym;

typedef struct {
    int out;            /* OUT_*, or -1: discarded */
    int keep;           /* gc mark */
    uint64_t addr;      /* final address */
    uint64_t off;       /* offset within the output section */
} ISec;

struct ObjFile {
    char *name;
    char *data;
    size_t size;
    Elf64_Ehdr *eh;
    Elf64_Shdr *sh;
    int nsh;
    char *shstr;
    Elf64_Sym *syms;
    int nsyms;
    char *strtab;
    ISec *isec;
    GSym **gsyms;       /* per symbol index: the global symbol, NULL for locals */
    ObjFile *next;
};

struct GSym {
    char *name;
    ObjFile *file;      /* defining file */
    int shndx;
    uint64_t value;
    uint64_t size;
    int type;
    int bind;           /* STB_GLOBAL / STB_WEAK of the definition */
    int defined;
    int is_common;
    uint64_t common_align;
    int referenced;
    int weak_ref_only;
    uint64_t addr;
    int got_index;      /* -1: none */
    ObjFile *first_ref;
};

typedef struct {
    LinkOptions *opt;
    ObjFile *files, *last;
    HashMap syms;
    GSym **symlist;
    int nsyms, capsyms;
    int errors;
    uint64_t out_addr[NOUT], out_size[NOUT], out_align[NOUT], out_foff[NOUT];
    GSym **got;
    int ngot, capgot;
    char **free_list;
    int nfree, capfree;
} Linker;

static Linker *L;

static void ld_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ld_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "ld: error: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    L->errors++;
}

static void track(char *p) {
    if (L->nfree == L->capfree) {
        L->capfree = L->capfree ? L->capfree * 2 : 32;
        L->free_list = xrealloc(L->free_list, sizeof(char *) * L->capfree);
    }
    L->free_list[L->nfree++] = p;
}

static GSym *get_gsym(const char *name) {
    GSym *g = hm_get(&L->syms, name, (int)strlen(name));
    if (g) return g;
    g = xcalloc(1, sizeof *g);
    g->name = xstrdup(name);
    g->got_index = -1;
    g->weak_ref_only = 1;
    hm_put(&L->syms, g->name, (int)strlen(g->name), g);
    if (L->nsyms == L->capsyms) {
        L->capsyms = L->capsyms ? L->capsyms * 2 : 256;
        L->symlist = xrealloc(L->symlist, sizeof(GSym *) * L->capsyms);
    }
    L->symlist[L->nsyms++] = g;
    return g;
}

/* ---- reading objects ------------------------------------------------------------------- */
static int check_elf(const char *name, const char *data, size_t size) {
    if (size < sizeof(Elf64_Ehdr) || memcmp(data, "\177ELF", 4)) {
        ld_error("%s: not an ELF object file", name);
        return 0;
    }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    if (eh->e_ident[4] != 2 || eh->e_ident[5] != 1 || eh->e_machine != EM_X86_64) {
        ld_error("%s: not an x86-64 ELF64 little-endian object", name);
        return 0;
    }
    if (eh->e_type != ET_REL) {
        ld_error("%s: not a relocatable object (ET_REL)", name);
        return 0;
    }
    if (eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > size) {
        ld_error("%s: truncated section header table", name);
        return 0;
    }
    return 1;
}

static int out_section_for(const char *name, Elf64_Shdr *s) {
    if (!(s->sh_flags & SHF_ALLOC)) return -1;
    if (s->sh_type == SHT_GROUP || s->sh_type == SHT_X86_64_UNWIND) return -1;
    if (!strcmp(name, ".eh_frame") || !strncmp(name, ".eh_frame", 9)) return -1;
    if (!strncmp(name, ".note", 5)) return -1;
    if (s->sh_flags & SHF_TLS) return -2;
    if (s->sh_type == SHT_INIT_ARRAY || !strncmp(name, ".init_array", 11) || !strncmp(name, ".ctors", 6)) return OUT_INIT;
    if (s->sh_type == SHT_FINI_ARRAY || !strncmp(name, ".fini_array", 11) || !strncmp(name, ".dtors", 6)) return OUT_FINI;
    if (s->sh_type == SHT_PREINIT_ARRAY) return OUT_PREINIT;
    if (s->sh_type == SHT_NOBITS) return OUT_BSS;
    if (s->sh_flags & SHF_EXECINSTR) return OUT_TEXT;
    if (s->sh_flags & SHF_WRITE) return OUT_DATA;
    return OUT_RODATA;
}

static ObjFile *parse_object(const char *name, char *data, size_t size) {
    if (!check_elf(name, data, size)) return NULL;
    ObjFile *f = xcalloc(1, sizeof *f);
    f->name = xstrdup(name);
    f->data = data;
    f->size = size;
    f->eh = (Elf64_Ehdr *)data;
    f->sh = (Elf64_Shdr *)(data + f->eh->e_shoff);
    f->nsh = f->eh->e_shnum;
    f->shstr = data + f->sh[f->eh->e_shstrndx].sh_offset;
    f->isec = xcalloc(f->nsh, sizeof(ISec));
    for (int i = 0; i < f->nsh; i++) {
        Elf64_Shdr *s = &f->sh[i];
        if (s->sh_type != SHT_NOBITS && s->sh_offset + s->sh_size > size) {
            ld_error("%s: section %d extends past the end of the file", name, i);
            return NULL;
        }
        if (s->sh_type == SHT_SYMTAB) {
            f->syms = (Elf64_Sym *)(data + s->sh_offset);
            f->nsyms = (int)(s->sh_size / sizeof(Elf64_Sym));
            f->strtab = data + f->sh[s->sh_link].sh_offset;
        }
        f->isec[i].out = i == 0 ? -1 : out_section_for(f->shstr + s->sh_name, s);
        if (f->isec[i].out == -2) {
            ld_error("%s: thread-local storage section %s is not supported", name, f->shstr + s->sh_name);
            f->isec[i].out = -1;
        }
    }
    f->gsyms = xcalloc(f->nsyms ? f->nsyms : 1, sizeof(GSym *));
    return f;
}

static void add_file(ObjFile *f) {
    if (L->last) L->last->next = f;
    else L->files = f;
    L->last = f;
}

/* Enter an object's global symbols into the symbol table. */
static void resolve_object(ObjFile *f) {
    for (int i = 1; i < f->nsyms; i++) {
        Elf64_Sym *s = &f->syms[i];
        int bind = ELF64_ST_BIND(s->st_info);
        if (bind == STB_LOCAL) continue;
        const char *name = f->strtab + s->st_name;
        GSym *g = get_gsym(name);
        f->gsyms[i] = g;
        if (s->st_shndx == SHN_UNDEF) {
            if (!g->first_ref) g->first_ref = f;
            if (bind != STB_WEAK) g->weak_ref_only = 0;
            continue;
        }
        if (s->st_shndx != SHN_COMMON && s->st_shndx != SHN_ABS && s->st_shndx < f->nsh &&
            f->isec[s->st_shndx].out < 0 && !(f->sh[s->st_shndx].sh_flags & SHF_ALLOC)) {
            /* defined in a discarded non-alloc section: ignore */
        }
        if (s->st_shndx == SHN_COMMON) {
            if (g->defined && !g->is_common) continue;     /* a real definition wins */
            if (!g->defined) {
                g->defined = 1;
                g->is_common = 1;
                g->file = f;
                g->size = s->st_size;
                g->common_align = s->st_value;
                g->type = STT_OBJECT;
                g->bind = bind;
            } else {
                if (s->st_size > g->size) g->size = s->st_size;
                if (s->st_value > g->common_align) g->common_align = s->st_value;
            }
            continue;
        }
        if (g->defined && !g->is_common) {
            if (bind == STB_WEAK) continue;
            if (g->bind == STB_WEAK) {
                /* strong replaces weak */
            } else {
                ld_error("multiple definition of `%s'; first defined in %s, again in %s", name, g->file->name, f->name);
                continue;
            }
        }
        g->defined = 1;
        g->is_common = 0;
        g->file = f;
        g->shndx = s->st_shndx;
        g->value = s->st_value;
        g->size = s->st_size;
        g->type = ELF64_ST_TYPE(s->st_info);
        g->bind = bind;
    }
}

/* ---- archives ---------------------------------------------------------------------------- */
typedef struct {
    char *name;
    size_t off, size;
    char **defs;        /* symbols it defines (NULL-terminated) */
    char *copy;         /* aligned copy of the member */
    int loaded;
} ArMem;

static char *member_name(const char *hdr, const char *longnames, size_t longsz) {
    char raw[17];
    memcpy(raw, hdr, 16);
    raw[16] = 0;
    if (raw[0] == '/' && raw[1] >= '0' && raw[1] <= '9' && longnames) {
        size_t o = strtoul(raw + 1, NULL, 10);
        if (o < longsz) {
            const char *s = longnames + o;
            size_t n = 0;
            while (o + n < longsz && s[n] != '/' && s[n] != '\n') n++;
            return astrndup(s, n);
        }
    }
    int n = 16;
    while (n > 0 && raw[n - 1] == ' ') n--;
    if (n > 0 && raw[n - 1] == '/') n--;
    return astrndup(raw, n);
}

static int load_archive(const char *path, char *data, size_t size) {
    size_t pos = 8;
    const char *longnames = NULL;
    size_t longsz = 0;
    ArMem *mem = NULL;
    int nmem = 0, cap = 0;
    while (pos + 60 <= size) {
        const char *h = data + pos;
        if (h[58] != '`' || h[59] != '\n') {
            ld_error("%s: malformed archive member header", path);
            break;
        }
        size_t msz = strtoul(h + 48, NULL, 10);
        size_t body = pos + 60;
        if (body + msz > size) {
            ld_error("%s: truncated archive", path);
            break;
        }
        if (h[0] == '/' && h[1] == '/' && h[2] == ' ') {
            longnames = data + body;
            longsz = msz;
        } else if (h[0] == '/' && (h[1] == ' ' || !memcmp(h, "/SYM64/", 7))) {
            /* symbol index: not needed, we read the members' symbol tables */
        } else {
            if (nmem == cap) {
                cap = cap ? cap * 2 : 32;
                mem = xrealloc(mem, sizeof(ArMem) * cap);
            }
            ArMem *m = &mem[nmem++];
            memset(m, 0, sizeof *m);
            m->name = member_name(h, longnames, longsz);
            m->off = body;
            m->size = msz;
        }
        pos = body + msz;
        if (pos & 1) pos++;
    }
    /* defined global symbols of each member */
    for (int i = 0; i < nmem; i++) {
        ArMem *m = &mem[i];
        m->copy = xmalloc(m->size ? m->size : 1);
        memcpy(m->copy, data + m->off, m->size);
        char *d = m->copy;
        if (m->size < sizeof(Elf64_Ehdr) || memcmp(d, "\177ELF", 4)) continue;
        Elf64_Ehdr *eh = (Elf64_Ehdr *)d;
        if (eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > m->size) continue;
        Elf64_Shdr *sh = (Elf64_Shdr *)(d + eh->e_shoff);
        Vec defs = {0};
        for (int k = 0; k < eh->e_shnum; k++) {
            if (sh[k].sh_type != SHT_SYMTAB) continue;
            Elf64_Sym *sy = (Elf64_Sym *)(d + sh[k].sh_offset);
            int n = (int)(sh[k].sh_size / sizeof(Elf64_Sym));
            char *st = d + sh[sh[k].sh_link].sh_offset;
            for (int j = 1; j < n; j++) {
                if (ELF64_ST_BIND(sy[j].st_info) == STB_LOCAL || sy[j].st_shndx == SHN_UNDEF) continue;
                vec_push(&defs, st + sy[j].st_name);
            }
        }
        m->defs = aalloc(sizeof(char *) * (defs.len + 1));
        for (int j = 0; j < defs.len; j++) m->defs[j] = defs.data[j];
        vec_free(&defs);
    }
    /* pull members while they resolve undefined symbols */
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < nmem; i++) {
            ArMem *m = &mem[i];
            if (m->loaded || !m->defs) continue;
            int need = 0;
            for (char **d = m->defs; *d; d++) {
                GSym *g = hm_get(&L->syms, *d, (int)strlen(*d));
                if (g && (!g->defined || g->is_common) && g->first_ref && !g->weak_ref_only) {
                    if (g->is_common) {
                        /* a common symbol does not pull a member (GNU ld default) */
                        continue;
                    }
                    need = 1;
                    break;
                }
            }
            if (!need) continue;
            m->loaded = 1;
            char *copy = m->copy;
            m->copy = NULL;
            track(copy);
            ObjFile *f = parse_object(aformat("%s(%s)", path, m->name), copy, m->size);
            if (!f) continue;
            add_file(f);
            resolve_object(f);
            changed = 1;
        }
    }
    for (int i = 0; i < nmem; i++) free(mem[i].copy);
    free(mem);
    return 0;
}

static int load_input(const char *path) {
    size_t size;
    char *data = read_file(path, &size);
    if (!data) {
        ld_error("cannot open %s", path);
        return -1;
    }
    track(data);
    if (L->opt->verbose) fprintf(stderr, "ld: reading %s\n", path);
    if (size >= 8 && !memcmp(data, "!<arch>\n", 8)) return load_archive(path, data, size);
    ObjFile *f = parse_object(path, data, size);
    if (!f) return -1;
    add_file(f);
    resolve_object(f);
    return 0;
}

/* ---- garbage collection of sections ------------------------------------------------------ */
static void mark_section(ObjFile *f, int idx);

static void mark_symbol_target(ObjFile *f, int symidx) {
    Elf64_Sym *s = &f->syms[symidx];
    GSym *g = f->gsyms[symidx];
    if (g) {
        if (g->defined && !g->is_common && g->file && g->shndx > 0 && g->shndx < g->file->nsh)
            mark_section(g->file, g->shndx);
        return;
    }
    if (s->st_shndx > 0 && s->st_shndx < f->nsh) mark_section(f, s->st_shndx);
}

static void mark_section(ObjFile *f, int idx) {
    if (f->isec[idx].keep || f->isec[idx].out < 0) return;
    f->isec[idx].keep = 1;
    /* iterative over relocation sections that apply to idx */
    for (int i = 0; i < f->nsh; i++) {
        Elf64_Shdr *r = &f->sh[i];
        if (r->sh_type != SHT_RELA || (int)r->sh_info != idx) continue;
        Elf64_Rela *rel = (Elf64_Rela *)(f->data + r->sh_offset);
        int n = (int)(r->sh_size / sizeof(Elf64_Rela));
        for (int k = 0; k < n; k++) {
            int si = (int)ELF64_R_SYM(rel[k].r_info);
            if (si > 0 && si < f->nsyms) mark_symbol_target(f, si);
        }
    }
}

static void gc_sections(GSym *entry) {
    if (!L->opt->gc_sections) {
        for (ObjFile *f = L->files; f; f = f->next)
            for (int i = 1; i < f->nsh; i++) f->isec[i].keep = f->isec[i].out >= 0;
        return;
    }
    if (entry && entry->defined && entry->file) mark_section(entry->file, entry->shndx);
    for (ObjFile *f = L->files; f; f = f->next)
        for (int i = 1; i < f->nsh; i++) {
            int o = f->isec[i].out;
            if (o == OUT_INIT || o == OUT_FINI || o == OUT_PREINIT) mark_section(f, i);
        }
}

/* ---- layout ------------------------------------------------------------------------------- */
static uint64_t sec_size(ObjFile *f, int i) { return f->sh[i].sh_size; }

static void layout(uint64_t base, uint64_t hdr_size) {
    uint64_t addr = base + hdr_size;
    uint64_t foff = hdr_size;
    for (int o = 0; o < NOUT; o++) {
        L->out_align[o] = 1;
        L->out_size[o] = 0;
    }
    /* sizes of output sections and offsets of input sections */
    for (int o = 0; o < NOUT; o++) {
        uint64_t sz = 0;
        for (ObjFile *f = L->files; f; f = f->next)
            for (int i = 1; i < f->nsh; i++) {
                if (f->isec[i].out != o || !f->isec[i].keep) continue;
                uint64_t al = f->sh[i].sh_addralign ? f->sh[i].sh_addralign : 1;
                if (al > L->out_align[o]) L->out_align[o] = al;
                sz = align_to(sz, al);
                f->isec[i].off = sz;
                sz += sec_size(f, i);
            }
        if (o == OUT_GOT) sz = (uint64_t)L->ngot * 8, L->out_align[o] = 8;
        if (o == OUT_BSS) {
            /* COMMON symbols go at the end of .bss */
            for (int k = 0; k < L->nsyms; k++) {
                GSym *g = L->symlist[k];
                if (!g->is_common) continue;
                uint64_t al = g->common_align ? g->common_align : 1;
                if (al > L->out_align[o]) L->out_align[o] = al;
                sz = align_to(sz, al);
                g->value = sz;
                sz += g->size;
            }
        }
        L->out_size[o] = sz;
    }
    /* addresses: text right after the headers; rodata and the RW group on new pages */
    for (int o = 0; o < NOUT; o++) {
        if (o == OUT_RODATA || o == OUT_INIT) {
            foff = align_to(foff, PAGE);
            addr = base + foff;
        }
        uint64_t al = L->out_align[o];
        if (al > PAGE) al = PAGE;
        addr = align_to(addr, al);
        foff = addr - base;
        L->out_addr[o] = addr;
        L->out_foff[o] = foff;
        addr += L->out_size[o];
        if (o != OUT_BSS) foff += L->out_size[o];
    }
    for (ObjFile *f = L->files; f; f = f->next)
        for (int i = 1; i < f->nsh; i++)
            if (f->isec[i].out >= 0 && f->isec[i].keep) f->isec[i].addr = L->out_addr[f->isec[i].out] + f->isec[i].off;
    for (int k = 0; k < L->nsyms; k++) {
        GSym *g = L->symlist[k];
        if (g->is_common) g->addr = L->out_addr[OUT_BSS] + g->value;
        else if (g->defined && g->file) {
            if (g->shndx == SHN_ABS) g->addr = g->value;
            else if (g->shndx > 0 && g->shndx < g->file->nsh) g->addr = g->file->isec[g->shndx].addr + g->value;
        }
    }
}

/* linker-defined symbols */
static void define_special(const char *name, uint64_t addr) {
    GSym *g = hm_get(&L->syms, name, (int)strlen(name));
    if (!g || (g->defined && !g->is_common)) return;
    g->defined = 1;
    g->is_common = 0;
    g->file = NULL;
    g->addr = addr;
    g->shndx = SHN_ABS;
}

/* the function containing a location, for error messages */
static const char *function_at(ObjFile *f, int shndx, uint64_t off) {
    for (int i = 1; i < f->nsyms; i++) {
        Elf64_Sym *s = &f->syms[i];
        if (s->st_shndx != shndx || ELF64_ST_TYPE(s->st_info) != STT_FUNC) continue;
        if (off >= s->st_value && off < s->st_value + (s->st_size ? s->st_size : 1)) return f->strtab + s->st_name;
    }
    return NULL;
}

static int got_slot(GSym *g) {
    if (g->got_index >= 0) return g->got_index;
    if (L->ngot == L->capgot) {
        L->capgot = L->capgot ? L->capgot * 2 : 16;
        L->got = xrealloc(L->got, sizeof(GSym *) * L->capgot);
    }
    L->got[L->ngot] = g;
    g->got_index = L->ngot++;
    return g->got_index;
}

/* GOT entries must exist before layout: scan for GOT relocations that cannot be relaxed */
static void scan_got(void) {
    for (ObjFile *f = L->files; f; f = f->next)
        for (int i = 1; i < f->nsh; i++) {
            Elf64_Shdr *r = &f->sh[i];
            if (r->sh_type != SHT_RELA) continue;
            int tgt = (int)r->sh_info;
            if (tgt <= 0 || tgt >= f->nsh || !f->isec[tgt].keep || f->isec[tgt].out < 0) continue;
            Elf64_Rela *rel = (Elf64_Rela *)(f->data + r->sh_offset);
            int n = (int)(r->sh_size / sizeof(Elf64_Rela));
            for (int k = 0; k < n; k++) {
                int t = (int)ELF64_R_TYPE(rel[k].r_info);
                if (t != R_X86_64_GOTPCREL && t != R_X86_64_GOTPCRELX && t != R_X86_64_REX_GOTPCRELX && t != R_X86_64_GOT32) continue;
                int si = (int)ELF64_R_SYM(rel[k].r_info);
                GSym *g = f->gsyms[si];
                unsigned char *p = (unsigned char *)f->data + f->sh[tgt].sh_offset + rel[k].r_offset;
                int relaxable = (t == R_X86_64_GOTPCRELX || t == R_X86_64_REX_GOTPCRELX) && rel[k].r_offset >= 2 && p[-2] == 0x8b;
                if (!relaxable) {
                    if (!g) {
                        /* GOT entry for a local symbol: make a hidden global */
                        g = get_gsym(aformat("%s.local.%d.%d", f->name, i, si));
                        g->defined = 1;
                        g->file = f;
                        g->shndx = f->syms[si].st_shndx;
                        g->value = f->syms[si].st_value;
                        f->gsyms[si] = g;
                    }
                    got_slot(g);
                }
            }
        }
}

static uint64_t sym_addr(ObjFile *f, int si, int *ok) {
    *ok = 1;
    Elf64_Sym *s = &f->syms[si];
    GSym *g = f->gsyms[si];
    if (g) {
        if (g->defined) return g->addr;
        if (g->weak_ref_only || ELF64_ST_BIND(s->st_info) == STB_WEAK) return 0;
        *ok = 0;
        return 0;
    }
    if (s->st_shndx == SHN_ABS) return s->st_value;
    if (s->st_shndx == SHN_UNDEF || s->st_shndx >= f->nsh) return s->st_value;
    ISec *is = &f->isec[s->st_shndx];
    if (is->out < 0 || !is->keep) {
        *ok = 2;
        return 0;
    }
    return is->addr + s->st_value;
}

static void put(unsigned char *p, uint64_t v, int n) {
    for (int i = 0; i < n; i++) p[i] = (unsigned char)(v >> (8 * i));
}

static void apply_relocs(unsigned char **outbuf) {
    for (ObjFile *f = L->files; f; f = f->next)
        for (int i = 1; i < f->nsh; i++) {
            Elf64_Shdr *r = &f->sh[i];
            if (r->sh_type == SHT_REL) {
                ld_error("%s: REL relocations are not supported", f->name);
                continue;
            }
            if (r->sh_type != SHT_RELA) continue;
            int tgt = (int)r->sh_info;
            if (tgt <= 0 || tgt >= f->nsh) continue;
            ISec *is = &f->isec[tgt];
            if (is->out < 0 || !is->keep) continue;
            if (f->sh[tgt].sh_type == SHT_NOBITS) continue;
            unsigned char *base = outbuf[is->out] + is->off;
            Elf64_Rela *rel = (Elf64_Rela *)(f->data + r->sh_offset);
            int n = (int)(r->sh_size / sizeof(Elf64_Rela));
            for (int k = 0; k < n; k++) {
                int type = (int)ELF64_R_TYPE(rel[k].r_info);
                int si = (int)ELF64_R_SYM(rel[k].r_info);
                if (type == R_X86_64_NONE) continue;
                if (rel[k].r_offset >= f->sh[tgt].sh_size) {
                    ld_error("%s: relocation offset out of range", f->name);
                    continue;
                }
                if (si >= f->nsyms) {
                    ld_error("%s: bad symbol index in relocation", f->name);
                    continue;
                }
                unsigned char *p = base + rel[k].r_offset;
                uint64_t P = is->addr + rel[k].r_offset;
                int ok;
                uint64_t S = sym_addr(f, si, &ok);
                int64_t A = rel[k].r_addend;
                if (ok == 0) {
                    GSym *g = f->gsyms[si];
                    const char *fn = function_at(f, tgt, rel[k].r_offset);
                    if (fn) fprintf(stderr, "ld: %s: in function `%s':\n", f->name, fn);
                    ld_error("%s: undefined reference to `%s'", f->name, g ? g->name : "?");
                    continue;
                }
                if (ok == 2) {
                    /* reference into a discarded section (e.g. from .eh_frame): ignore */
                    S = 0;
                }
                uint64_t v;
                int size;
                int check = 0;  /* 1 signed 32, 2 unsigned 32 */
                switch (type) {
                case R_X86_64_64: v = S + A; size = 8; break;
                case R_X86_64_PC64: v = S + A - P; size = 8; break;
                case R_X86_64_PC32:
                case R_X86_64_PLT32: v = S + A - P; size = 4; check = 1; break;
                case R_X86_64_32: v = S + A; size = 4; check = 2; break;
                case R_X86_64_32S: v = S + A; size = 4; check = 1; break;
                case R_X86_64_16: v = S + A; size = 2; break;
                case R_X86_64_PC16: v = S + A - P; size = 2; break;
                case R_X86_64_8: v = S + A; size = 1; break;
                case R_X86_64_PC8: v = S + A - P; size = 1; break;
                case R_X86_64_GOTPCREL:
                case R_X86_64_GOTPCRELX:
                case R_X86_64_REX_GOTPCRELX: {
                    GSym *g = f->gsyms[si];
                    if (g && g->got_index >= 0) {
                        v = L->out_addr[OUT_GOT] + (uint64_t)g->got_index * 8 + A - P;
                    } else {
                        /* relaxed: mov foo@GOTPCREL(%rip), %r -> lea foo(%rip), %r */
                        p[-2] = 0x8d;
                        v = S + A - P;
                    }
                    size = 4;
                    check = 1;
                    break;
                }
                default:
                    ld_error("%s: unsupported relocation type %d", f->name, type);
                    continue;
                }
                if (check == 1 && ((int64_t)v < INT32_MIN || (int64_t)v > INT32_MAX))
                    ld_error("%s: relocation truncated to fit (type %d)", f->name, type);
                if (check == 2 && v > UINT32_MAX)
                    ld_error("%s: relocation truncated to fit (type %d)", f->name, type);
                put(p, v, size);
            }
        }
    /* GOT contents */
    for (int i = 0; i < L->ngot; i++) put(outbuf[OUT_GOT] + i * 8, L->got[i]->addr, 8);
}

/* ---- output ------------------------------------------------------------------------------ */
static int write_output(uint64_t entry, unsigned char **outbuf, int nphdr) {
    StrBuf o = {0};
    Elf64_Ehdr eh;
    memset(&eh, 0, sizeof eh);
    memcpy(eh.e_ident, "\177ELF", 4);
    eh.e_ident[4] = 2;
    eh.e_ident[5] = 1;
    eh.e_ident[6] = 1;
    eh.e_type = ET_EXEC;
    eh.e_machine = EM_X86_64;
    eh.e_version = EV_CURRENT;
    eh.e_entry = entry;
    eh.e_phoff = sizeof(Elf64_Ehdr);
    eh.e_ehsize = sizeof(Elf64_Ehdr);
    eh.e_phentsize = sizeof(Elf64_Phdr);
    eh.e_phnum = (uint16_t)nphdr;
    eh.e_shentsize = sizeof(Elf64_Shdr);
    uint64_t base = L->opt->text_base;
    /* program headers */
    Elf64_Phdr ph[4];
    memset(ph, 0, sizeof ph);
    int np = 0;
    uint64_t text_end = L->out_addr[OUT_TEXT] + L->out_size[OUT_TEXT];
    ph[np].p_type = PT_LOAD;
    ph[np].p_flags = PF_R | PF_X;
    ph[np].p_offset = 0;
    ph[np].p_vaddr = ph[np].p_paddr = base;
    ph[np].p_filesz = ph[np].p_memsz = text_end - base;
    ph[np].p_align = PAGE;
    np++;
    if (L->out_size[OUT_RODATA]) {
        ph[np].p_type = PT_LOAD;
        ph[np].p_flags = PF_R;
        ph[np].p_offset = L->out_foff[OUT_RODATA];
        ph[np].p_vaddr = ph[np].p_paddr = L->out_addr[OUT_RODATA];
        ph[np].p_filesz = ph[np].p_memsz = L->out_size[OUT_RODATA];
        ph[np].p_align = PAGE;
        np++;
    }
    uint64_t rw_start = L->out_addr[OUT_INIT];
    uint64_t rw_file_end = L->out_addr[OUT_GOT] + L->out_size[OUT_GOT];
    uint64_t rw_end = L->out_addr[OUT_BSS] + L->out_size[OUT_BSS];
    if (rw_end > rw_start) {
        ph[np].p_type = PT_LOAD;
        ph[np].p_flags = PF_R | PF_W;
        ph[np].p_offset = L->out_foff[OUT_INIT];
        ph[np].p_vaddr = ph[np].p_paddr = rw_start;
        ph[np].p_filesz = rw_file_end - rw_start;
        ph[np].p_memsz = rw_end - rw_start;
        ph[np].p_align = PAGE;
        np++;
    }
    ph[np].p_type = PT_GNU_STACK;
    ph[np].p_flags = PF_R | PF_W;
    ph[np].p_align = 16;
    np++;
    eh.e_phnum = (uint16_t)np;

    /* file image up to the end of the RW file part */
    uint64_t file_end = L->out_foff[OUT_GOT] + L->out_size[OUT_GOT];
    if (file_end < L->out_foff[OUT_RODATA] + L->out_size[OUT_RODATA]) file_end = L->out_foff[OUT_RODATA] + L->out_size[OUT_RODATA];
    if (file_end < text_end - base) file_end = text_end - base;
    unsigned char *img = xcalloc(1, file_end ? file_end : 1);
    memcpy(img, &eh, sizeof eh);
    memcpy(img + sizeof eh, ph, sizeof(Elf64_Phdr) * np);
    for (int s = 0; s < NOUT; s++) {
        if (s == OUT_BSS || !L->out_size[s]) continue;
        memcpy(img + L->out_foff[s], outbuf[s], L->out_size[s]);
    }
    sb_add(&o, img, file_end);
    free(img);

    /* symbol table and section headers (for nm, gdb, readelf) */
    StrBuf strtab = {0}, shstr = {0}, symtab = {0};
    sb_putc(&strtab, 0);
    sb_putc(&shstr, 0);
    Elf64_Sym null;
    memset(&null, 0, sizeof null);
    sb_add(&symtab, &null, sizeof null);
    int shidx[NOUT];
    int nsh = 1;
    for (int s = 0; s < NOUT; s++) shidx[s] = L->out_size[s] ? nsh++ : 0;
    int symtab_i = nsh++, strtab_i = nsh++, shstr_i = nsh++;
    int nlocal = 1;
    if (!L->opt->print_map) {
        /* local function and object symbols first */
        for (ObjFile *f = L->files; f; f = f->next)
            for (int i = 1; i < f->nsyms; i++) {
                Elf64_Sym *s = &f->syms[i];
                int t = ELF64_ST_TYPE(s->st_info);
                if (ELF64_ST_BIND(s->st_info) != STB_LOCAL || (t != STT_FUNC && t != STT_OBJECT)) continue;
                if (s->st_shndx == 0 || s->st_shndx >= f->nsh) continue;
                ISec *is = &f->isec[s->st_shndx];
                if (is->out < 0 || !is->keep) continue;
                Elf64_Sym n = *s;
                n.st_name = (uint32_t)strtab.len;
                sb_add(&strtab, f->strtab + s->st_name, strlen(f->strtab + s->st_name) + 1);
                n.st_value = is->addr + s->st_value;
                n.st_shndx = (uint16_t)shidx[is->out];
                sb_add(&symtab, &n, sizeof n);
                nlocal++;
            }
        for (int k = 0; k < L->nsyms; k++) {
            GSym *g = L->symlist[k];
            if (!g->defined || strstr(g->name, ".local.")) continue;
            if (g->file && !g->is_common && g->shndx > 0 && g->shndx < g->file->nsh &&
                (!g->file->isec[g->shndx].keep || g->file->isec[g->shndx].out < 0))
                continue;
            Elf64_Sym n;
            memset(&n, 0, sizeof n);
            n.st_name = (uint32_t)strtab.len;
            sb_add(&strtab, g->name, strlen(g->name) + 1);
            n.st_info = ELF64_ST_INFO(g->bind == STB_WEAK ? STB_WEAK : STB_GLOBAL, g->type);
            n.st_value = g->addr;
            n.st_size = g->size;
            if (g->is_common) n.st_shndx = (uint16_t)shidx[OUT_BSS];
            else if (!g->file || g->shndx == SHN_ABS) n.st_shndx = SHN_ABS;
            else n.st_shndx = (uint16_t)shidx[g->file->isec[g->shndx].out];
            sb_add(&symtab, &n, sizeof n);
        }
    }
    Elf64_Shdr *sh = xcalloc(nsh, sizeof(Elf64_Shdr));
    for (int s = 0; s < NOUT; s++) {
        if (!shidx[s]) continue;
        Elf64_Shdr *h = &sh[shidx[s]];
        h->sh_name = (uint32_t)shstr.len;
        sb_add(&shstr, out_names[s], strlen(out_names[s]) + 1);
        h->sh_type = s == OUT_BSS ? SHT_NOBITS : s == OUT_INIT ? SHT_INIT_ARRAY : s == OUT_FINI ? SHT_FINI_ARRAY :
                     s == OUT_PREINIT ? SHT_PREINIT_ARRAY : SHT_PROGBITS;
        h->sh_flags = SHF_ALLOC | (s == OUT_TEXT ? SHF_EXECINSTR : 0) | (s >= OUT_INIT ? SHF_WRITE : 0);
        h->sh_addr = L->out_addr[s];
        h->sh_offset = L->out_foff[s];
        h->sh_size = L->out_size[s];
        h->sh_addralign = L->out_align[s];
        if (s == OUT_INIT || s == OUT_FINI || s == OUT_PREINIT || s == OUT_GOT) h->sh_entsize = 8;
    }
    while (o.len % 8) sb_putc(&o, 0);
    sh[symtab_i].sh_name = (uint32_t)shstr.len;
    sb_add(&shstr, ".symtab", 8);
    sh[symtab_i].sh_type = SHT_SYMTAB;
    sh[symtab_i].sh_offset = o.len;
    sh[symtab_i].sh_size = symtab.len;
    sh[symtab_i].sh_link = (uint32_t)strtab_i;
    sh[symtab_i].sh_info = (uint32_t)nlocal;
    sh[symtab_i].sh_addralign = 8;
    sh[symtab_i].sh_entsize = sizeof(Elf64_Sym);
    sb_add(&o, symtab.p, symtab.len);
    sh[strtab_i].sh_name = (uint32_t)shstr.len;
    sb_add(&shstr, ".strtab", 8);
    sh[strtab_i].sh_type = SHT_STRTAB;
    sh[strtab_i].sh_offset = o.len;
    sh[strtab_i].sh_size = strtab.len;
    sh[strtab_i].sh_addralign = 1;
    sb_add(&o, strtab.p, strtab.len);
    sh[shstr_i].sh_name = (uint32_t)shstr.len;
    sb_add(&shstr, ".shstrtab", 10);
    sh[shstr_i].sh_type = SHT_STRTAB;
    sh[shstr_i].sh_offset = o.len;
    sh[shstr_i].sh_size = shstr.len;
    sh[shstr_i].sh_addralign = 1;
    sb_add(&o, shstr.p, shstr.len);
    while (o.len % 8) sb_putc(&o, 0);
    Elf64_Ehdr *e = (Elf64_Ehdr *)o.p;
    e->e_shoff = o.len;
    e->e_shnum = (uint16_t)nsh;
    e->e_shstrndx = (uint16_t)shstr_i;
    sb_add(&o, sh, sizeof(Elf64_Shdr) * nsh);
    free(sh);
    sb_free(&strtab);
    sb_free(&shstr);
    sb_free(&symtab);

    const char *out = L->opt->output ? L->opt->output : "a.out";
    unlink(out);
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    int r = 0;
    if (fd < 0) {
        ld_error("cannot create %s", out);
        r = -1;
    } else {
        size_t done = 0;
        while (done < o.len) {
            ssize_t w = write(fd, o.p + done, o.len - done);
            if (w <= 0) {
                ld_error("write error on %s", out);
                r = -1;
                break;
            }
            done += (size_t)w;
        }
        close(fd);
        if (r) unlink(out);
    }
    sb_free(&o);
    return r;
}

int link_files(LinkOptions *opt) {
    Linker ln;
    memset(&ln, 0, sizeof ln);
    L = &ln;
    ln.opt = opt;
    if (!opt->text_base) opt->text_base = 0x400000;
    const char *entry_name = opt->entry ? opt->entry : "_start";
    GSym *entry = get_gsym(entry_name);
    entry->weak_ref_only = 0;
    entry->first_ref = (ObjFile *)1;    /* the entry point counts as referenced */
    /* names the linker can define, referenced from crt code sometimes */
    for (int i = 0; i < opt->inputs.len; i++) load_input(opt->inputs.data[i]);
    if (entry->first_ref == (ObjFile *)1) entry->first_ref = NULL;
    if (!ln.errors && !entry->defined) {
        ld_error("entry symbol `%s' not found", entry_name);
    }
    int r = ln.errors ? 1 : 0;
    if (!r) {
        gc_sections(entry);
        scan_got();
        uint64_t hdr = sizeof(Elf64_Ehdr) + 4 * sizeof(Elf64_Phdr);
        layout(opt->text_base, hdr);
        uint64_t data_end = L->out_addr[OUT_GOT] + L->out_size[OUT_GOT];
        define_special("__executable_start", opt->text_base);
        define_special("__ehdr_start", opt->text_base);
        define_special("_etext", L->out_addr[OUT_TEXT] + L->out_size[OUT_TEXT]);
        define_special("etext", L->out_addr[OUT_TEXT] + L->out_size[OUT_TEXT]);
        define_special("__etext", L->out_addr[OUT_TEXT] + L->out_size[OUT_TEXT]);
        define_special("_edata", data_end);
        define_special("edata", data_end);
        define_special("__bss_start", L->out_addr[OUT_BSS]);
        define_special("_end", L->out_addr[OUT_BSS] + L->out_size[OUT_BSS]);
        define_special("end", L->out_addr[OUT_BSS] + L->out_size[OUT_BSS]);
        define_special("__init_array_start", L->out_addr[OUT_INIT]);
        define_special("__init_array_end", L->out_addr[OUT_INIT] + L->out_size[OUT_INIT]);
        define_special("__fini_array_start", L->out_addr[OUT_FINI]);
        define_special("__fini_array_end", L->out_addr[OUT_FINI] + L->out_size[OUT_FINI]);
        define_special("__preinit_array_start", L->out_addr[OUT_PREINIT]);
        define_special("__preinit_array_end", L->out_addr[OUT_PREINIT] + L->out_size[OUT_PREINIT]);
        define_special("_GLOBAL_OFFSET_TABLE_", L->out_addr[OUT_GOT]);
        unsigned char *outbuf[NOUT];
        for (int s = 0; s < NOUT; s++) outbuf[s] = xcalloc(1, L->out_size[s] ? L->out_size[s] : 1);
        for (ObjFile *f = L->files; f; f = f->next)
            for (int i = 1; i < f->nsh; i++) {
                ISec *is = &f->isec[i];
                if (is->out < 0 || !is->keep || f->sh[i].sh_type == SHT_NOBITS) continue;
                memcpy(outbuf[is->out] + is->off, f->data + f->sh[i].sh_offset, f->sh[i].sh_size);
            }
        apply_relocs(outbuf);
        if (!ln.errors) {
            if (opt->verbose) {
                for (int s = 0; s < NOUT; s++)
                    if (L->out_size[s])
                        fprintf(stderr, "ld: %-14s 0x%08llx %8llu bytes\n", out_names[s],
                                (unsigned long long)L->out_addr[s], (unsigned long long)L->out_size[s]);
            }
            if (write_output(entry->addr, outbuf, 4) < 0) ln.errors++;
        }
        for (int s = 0; s < NOUT; s++) free(outbuf[s]);
        r = ln.errors ? 1 : 0;
    }
    /* free everything */
    for (ObjFile *f = ln.files; f;) {
        ObjFile *n = f->next;
        free(f->name);
        free(f->isec);
        free(f->gsyms);
        free(f);
        f = n;
    }
    for (int i = 0; i < ln.nsyms; i++) {
        free(ln.symlist[i]->name);
        free(ln.symlist[i]);
    }
    for (int i = 0; i < ln.nfree; i++) free(ln.free_list[i]);
    free(ln.free_list);
    free(ln.symlist);
    free(ln.got);
    hm_free(&ln.syms);
    L = NULL;
    return r;
}

/* ---- the "ld" command ---------------------------------------------------------------- */
static char *find_lib(Vec *dirs, const char *name) {
    for (int i = 0; i < dirs->len; i++) {
        char *p = aformat("%s/lib%s.a", (char *)dirs->data[i], name);
        struct stat st;
        if (stat(p, &st) == 0) return p;
    }
    return NULL;
}

int ld_main(int argc, char **argv) {
    progname = "ld";
    LinkOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.output = "a.out";
    Vec dirs = {0};
    /* -L must apply to every -l, wherever it appears */
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "-L", 2)) vec_push(&dirs, argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[i + 1] : ""));
    }
    vec_push(&dirs, "/usr/lib");
    vec_push(&dirs, "/lib");
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) opt.output = argv[++i];
        else if (!strcmp(a, "-e") && i + 1 < argc) opt.entry = argv[++i];
        else if (!strncmp(a, "--entry=", 8)) opt.entry = a + 8;
        else if (!strncmp(a, "-L", 2)) {
            if (!a[2]) i++;
        } else if (!strncmp(a, "-l", 2)) {
            const char *n = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : "");
            char *p = find_lib(&dirs, n);
            if (!p) {
                fprintf(stderr, "ld: cannot find -l%s\n", n);
                return 1;
            }
            vec_push(&opt.inputs, p);
        } else if (!strcmp(a, "--gc-sections")) opt.gc_sections = 1;
        else if (!strcmp(a, "--no-gc-sections")) opt.gc_sections = 0;
        else if (!strcmp(a, "-s") || !strcmp(a, "--strip-all")) opt.print_map = 1;
        else if (!strcmp(a, "--verbose") || !strcmp(a, "-v")) opt.verbose = 1;
        else if (!strncmp(a, "-Ttext-segment=", 15)) opt.text_base = strtoull(a + 15, NULL, 0);
        else if (!strcmp(a, "-static") || !strcmp(a, "-nostdlib") || !strcmp(a, "--build-id=none") ||
                 !strcmp(a, "-no-pie") || !strcmp(a, "--no-relax") || !strcmp(a, "-N") || !strcmp(a, "--as-needed"))
            ;
        else if (!strcmp(a, "-z") || !strcmp(a, "-m")) i++;
        else if (!strcmp(a, "--version")) {
            printf("kern36 ld (static x86-64 ELF linker)\n");
            return 0;
        } else if (a[0] == '-' && a[1]) {
            fprintf(stderr, "ld: unknown option %s\n"
                            "usage: ld [-o out] [-e entry] [-Ldir] [-lname] [--gc-sections] [-s] files...\n", a);
            return 1;
        } else vec_push(&opt.inputs, a);
    }
    if (!opt.inputs.len) {
        fprintf(stderr, "ld: no input files\n");
        return 1;
    }
    return link_files(&opt);
}
