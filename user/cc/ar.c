/* ar.c - the archive tool (ar), and the small object inspectors nm and size.
 *
 * Archive format (System V / GNU): "!<arch>\n", then for each member a 60-byte header
 * (name/, date, uid, gid, mode, size, "`\n") and the contents padded to an even size.
 * Names longer than 15 bytes live in a "//" member; "/" is the symbol index: a 32-bit
 * big-endian count, that many big-endian member offsets, then the NUL-terminated names.
 * Our ar writes deterministic archives (dates, uids and gids are 0) with an index. */
#include "cc.h"
#include "elf.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>

typedef struct {
    char *name;
    char *data;
    size_t size;
    int mode;
} ArMember;

typedef struct {
    ArMember *m;
    int n, cap;
} ArList;

static void ar_add(ArList *l, const char *name, char *data, size_t size, int mode) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->m = xrealloc(l->m, sizeof(ArMember) * l->cap);
    }
    l->m[l->n].name = xstrdup(name);
    l->m[l->n].data = data;
    l->m[l->n].size = size;
    l->m[l->n].mode = mode;
    l->n++;
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* read an archive into a list; returns 0 if not an archive */
static int ar_read(const char *path, ArList *l, int quiet) {
    size_t size;
    char *data = read_file(path, &size);
    if (!data) return -1;
    if (size < 8 || memcmp(data, "!<arch>\n", 8)) {
        if (!quiet) fprintf(stderr, "%s: %s: not an archive\n", progname, path);
        free(data);
        return 0;
    }
    size_t pos = 8;
    char *longnames = NULL;
    size_t longsz = 0;
    while (pos + 60 <= size) {
        char *h = data + pos;
        size_t msz = strtoul(h + 48, NULL, 10);
        int mode = (int)strtol(h + 40, NULL, 8);
        size_t body = pos + 60;
        if (body + msz > size) break;
        if (h[0] == '/' && h[1] == '/' && h[2] == ' ') {
            longnames = data + body;
            longsz = msz;
        } else if (h[0] == '/' && (h[1] == ' ' || !memcmp(h, "/SYM64/", 7))) {
            /* index: rebuilt on write */
        } else {
            char name[256];
            if (h[0] == '/' && longnames) {
                size_t o = strtoul(h + 1, NULL, 10), k = 0;
                while (o + k < longsz && longnames[o + k] != '/' && longnames[o + k] != '\n' && k < sizeof name - 1) {
                    name[k] = longnames[o + k];
                    k++;
                }
                name[k] = 0;
            } else {
                int k = 0;
                while (k < 16 && h[k] != '/' && h[k] != ' ') {
                    name[k] = h[k];
                    k++;
                }
                name[k] = 0;
            }
            char *copy = xmalloc(msz ? msz : 1);
            memcpy(copy, data + body, msz);
            ar_add(l, name, copy, msz, mode ? mode : 0644);
        }
        pos = body + msz;
        if (pos & 1) pos++;
    }
    free(data);
    return 1;
}

/* global symbols defined by an object (for the index) */
static void obj_defined(char *d, size_t size, Vec *out) {
    if (size < sizeof(Elf64_Ehdr) || memcmp(d, "\177ELF", 4)) return;
    Elf64_Ehdr *eh = (Elf64_Ehdr *)d;
    if (eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > size) return;
    Elf64_Shdr *sh = (Elf64_Shdr *)(d + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_SYMTAB) continue;
        Elf64_Sym *s = (Elf64_Sym *)(d + sh[i].sh_offset);
        int n = (int)(sh[i].sh_size / sizeof(Elf64_Sym));
        char *str = d + sh[sh[i].sh_link].sh_offset;
        for (int k = 1; k < n; k++)
            if (ELF64_ST_BIND(s[k].st_info) != STB_LOCAL && s[k].st_shndx != SHN_UNDEF) vec_push(out, str + s[k].st_name);
    }
}

static void put_be32(StrBuf *b, uint32_t v) {
    unsigned char c[4] = {(unsigned char)(v >> 24), (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v};
    sb_add(b, c, 4);
}

static void header(StrBuf *b, const char *name, size_t size, int mode) {
    char h[61];
    snprintf(h, sizeof h, "%-16s%-12d%-6d%-6d%-8o%-10lu`\n", name, 0, 0, 0, mode, (unsigned long)size);
    sb_add(b, h, 60);
}

static int ar_write(const char *path, ArList *l, int with_index) {
    StrBuf longn = {0};
    char **hname = xcalloc(l->n ? l->n : 1, sizeof(char *));
    for (int i = 0; i < l->n; i++) {
        const char *nm = l->m[i].name;
        if (strlen(nm) <= 15) {
            hname[i] = xmalloc(strlen(nm) + 2);
            sprintf(hname[i], "%s/", nm);
        } else {
            hname[i] = xmalloc(24);
            sprintf(hname[i], "/%lu", (unsigned long)longn.len);
            sb_puts(&longn, nm);
            sb_puts(&longn, "/\n");
        }
    }
    /* index: count symbols first to know the member offsets */
    Vec *syms = xcalloc(l->n ? l->n : 1, sizeof(Vec));
    size_t nsym = 0, strsz = 0;
    if (with_index)
        for (int i = 0; i < l->n; i++) {
            obj_defined(l->m[i].data, l->m[i].size, &syms[i]);
            nsym += syms[i].len;
            for (int k = 0; k < syms[i].len; k++) strsz += strlen(syms[i].data[k]) + 1;
        }
    size_t index_size = with_index && nsym ? 4 + 4 * nsym + strsz : 0;
    size_t pos = 8;
    if (index_size) pos += 60 + index_size + (index_size & 1);
    if (longn.len) pos += 60 + longn.len + (longn.len & 1);
    uint32_t *offs = xcalloc(l->n ? l->n : 1, sizeof(uint32_t));
    for (int i = 0; i < l->n; i++) {
        offs[i] = (uint32_t)pos;
        pos += 60 + l->m[i].size + (l->m[i].size & 1);
    }
    StrBuf b = {0};
    sb_add(&b, "!<arch>\n", 8);
    if (index_size) {
        header(&b, "/", index_size, 0);
        put_be32(&b, (uint32_t)nsym);
        for (int i = 0; i < l->n; i++)
            for (int k = 0; k < syms[i].len; k++) put_be32(&b, offs[i]);
        for (int i = 0; i < l->n; i++)
            for (int k = 0; k < syms[i].len; k++) sb_add(&b, syms[i].data[k], strlen(syms[i].data[k]) + 1);
        if (index_size & 1) sb_putc(&b, '\n');
    }
    if (longn.len) {
        header(&b, "//", longn.len, 0);
        sb_add(&b, longn.p, longn.len);
        if (longn.len & 1) sb_putc(&b, '\n');
    }
    for (int i = 0; i < l->n; i++) {
        header(&b, hname[i], l->m[i].size, l->m[i].mode);
        sb_add(&b, l->m[i].data, l->m[i].size);
        if (l->m[i].size & 1) sb_putc(&b, '\n');
    }
    int r = write_file(path, b.p, b.len);
    if (r < 0) fprintf(stderr, "%s: cannot write %s\n", progname, path);
    for (int i = 0; i < l->n; i++) {
        free(hname[i]);
        vec_free(&syms[i]);
    }
    free(hname);
    free(syms);
    free(offs);
    sb_free(&b);
    sb_free(&longn);
    return r;
}

static void ar_usage(void) {
    fprintf(stderr, "usage: ar {r|q|t|x|d}[cvs] archive [files...]\n"
                    "  r  insert or replace files     q  append files\n"
                    "  t  list members                x  extract members (all if none named)\n"
                    "  d  delete members              s  (re)build the symbol index\n"
                    "  c  do not warn when creating   v  verbose\n");
}

int ar_main(int argc, char **argv) {
    progname = "ar";
    if (argc < 3) {
        ar_usage();
        return 1;
    }
    const char *ops = argv[1];
    if (*ops == '-') ops++;
    char op = 0;
    int verbose = 0, create = 0, index = 0;
    for (const char *p = ops; *p; p++) {
        switch (*p) {
        case 'r': case 'q': case 't': case 'x': case 'd':
            if (op) {
                ar_usage();
                return 1;
            }
            op = *p;
            break;
        case 'c': create = 1; break;
        case 'v': verbose = 1; break;
        case 's': index = 1; break;
        case 'u': case 'D': case 'U': break;
        default:
            fprintf(stderr, "ar: unknown option '%c'\n", *p);
            ar_usage();
            return 1;
        }
    }
    if (!op && index) op = 's';
    if (!op) {
        ar_usage();
        return 1;
    }
    const char *archive = argv[2];
    ArList l = {0};
    int r = ar_read(archive, &l, 0);
    if (r == 0) return 1;
    int exists = r > 0;
    if (!exists && (op == 't' || op == 'x' || op == 'd' || op == 's')) {
        fprintf(stderr, "ar: %s: No such file or directory\n", archive);
        return 1;
    }
    int status = 0;
    if (op == 't') {
        for (int i = 0; i < l.n; i++) {
            int listed = argc == 3;
            for (int k = 3; k < argc; k++)
                if (!strcmp(argv[k], l.m[i].name)) listed = 1;
            if (!listed) continue;
            if (verbose) printf("rw-r--r-- 0/0 %8lu %s\n", (unsigned long)l.m[i].size, l.m[i].name);
            else printf("%s\n", l.m[i].name);
        }
        return 0;
    }
    if (op == 'x') {
        for (int i = 0; i < l.n; i++) {
            int want = argc == 3;
            for (int k = 3; k < argc; k++)
                if (!strcmp(argv[k], l.m[i].name)) want = 1;
            if (!want) continue;
            if (verbose) printf("x - %s\n", l.m[i].name);
            if (write_file(l.m[i].name, l.m[i].data, l.m[i].size) < 0) {
                fprintf(stderr, "ar: cannot write %s\n", l.m[i].name);
                status = 1;
            }
        }
        return status;
    }
    if (op == 'd') {
        for (int k = 3; k < argc; k++) {
            int found = 0;
            for (int i = 0; i < l.n; i++) {
                if (strcmp(argv[k], l.m[i].name)) continue;
                if (verbose) printf("d - %s\n", l.m[i].name);
                free(l.m[i].name);
                free(l.m[i].data);
                memmove(&l.m[i], &l.m[i + 1], sizeof(ArMember) * (l.n - i - 1));
                l.n--;
                found = 1;
                break;
            }
            if (!found) {
                fprintf(stderr, "ar: %s: not found in archive\n", argv[k]);
                status = 1;
            }
        }
        return ar_write(archive, &l, 1) < 0 ? 1 : status;
    }
    if (op == 'r' || op == 'q') {
        if (!exists && !create) fprintf(stderr, "ar: creating %s\n", archive);
        for (int k = 3; k < argc; k++) {
            size_t size;
            char *data = read_file(argv[k], &size);
            if (!data) {
                fprintf(stderr, "ar: %s: No such file or directory\n", argv[k]);
                status = 1;
                continue;
            }
            const char *nm = base_name(argv[k]);
            int replaced = 0;
            if (op == 'r')
                for (int i = 0; i < l.n; i++)
                    if (!strcmp(l.m[i].name, nm)) {
                        free(l.m[i].data);
                        l.m[i].data = data;
                        l.m[i].size = size;
                        replaced = 1;
                        if (verbose) printf("r - %s\n", nm);
                        break;
                    }
            if (!replaced) {
                if (verbose) printf("a - %s\n", nm);
                ar_add(&l, nm, data, size, 0644);
            }
        }
        if (status) return status;
    }
    return ar_write(archive, &l, 1) < 0 ? 1 : status;
}

/* ---- nm and size --------------------------------------------------------------------- */
typedef struct {
    char *name;
    uint64_t value;
    char type;
} NmSym;

static int nm_cmp(const void *a, const void *b) {
    const NmSym *x = a, *y = b;
    int c = strcmp(x->name, y->name);
    if (c) return c;
    return x->value < y->value ? -1 : x->value > y->value;
}

static char sym_letter(Elf64_Ehdr *eh, Elf64_Shdr *sh, Elf64_Sym *s) {
    int bind = ELF64_ST_BIND(s->st_info);
    char c;
    if (s->st_shndx == SHN_UNDEF) return bind == STB_WEAK ? 'w' : 'U';
    if (s->st_shndx == SHN_ABS) c = 'a';
    else if (s->st_shndx == SHN_COMMON) return 'C';
    else if (s->st_shndx >= eh->e_shnum) c = '?';
    else {
        Elf64_Shdr *x = &sh[s->st_shndx];
        if (x->sh_type == SHT_NOBITS) c = 'b';
        else if (x->sh_flags & SHF_EXECINSTR) c = 't';
        else if (x->sh_flags & SHF_WRITE) c = 'd';
        else if (x->sh_flags & SHF_ALLOC) c = 'r';
        else c = 'n';
    }
    if (bind == STB_WEAK) return ELF64_ST_TYPE(s->st_info) == STT_OBJECT ? 'V' : 'W';
    if (bind != STB_LOCAL && c >= 'a' && c <= 'z') c = (char)(c - 32);
    return c;
}

static int nm_object(const char *name, char *d, size_t size, int show_name, int undef_only, int extern_only) {
    if (size < sizeof(Elf64_Ehdr) || memcmp(d, "\177ELF", 4)) {
        fprintf(stderr, "nm: %s: file format not recognized\n", name);
        return 1;
    }
    Elf64_Ehdr *eh = (Elf64_Ehdr *)d;
    if (eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > size) {
        fprintf(stderr, "nm: %s: truncated file\n", name);
        return 1;
    }
    Elf64_Shdr *sh = (Elf64_Shdr *)(d + eh->e_shoff);
    if (show_name) printf("\n%s:\n", name);
    Vec v = {0};
    int found = 0;
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_SYMTAB) continue;
        found = 1;
        Elf64_Sym *s = (Elf64_Sym *)(d + sh[i].sh_offset);
        int n = (int)(sh[i].sh_size / sizeof(Elf64_Sym));
        char *str = d + sh[sh[i].sh_link].sh_offset;
        for (int k = 1; k < n; k++) {
            int t = ELF64_ST_TYPE(s[k].st_info);
            if (t == STT_SECTION || t == STT_FILE || !s[k].st_name) continue;
            char c = sym_letter(eh, sh, &s[k]);
            if (undef_only && c != 'U' && c != 'w') continue;
            if (extern_only && ELF64_ST_BIND(s[k].st_info) == STB_LOCAL) continue;
            NmSym *ns = xmalloc(sizeof *ns);
            ns->name = str + s[k].st_name;
            ns->value = s[k].st_value;
            ns->type = c;
            vec_push(&v, ns);
        }
    }
    if (!found) fprintf(stderr, "nm: %s: no symbols\n", name);
    NmSym *arr = xcalloc(v.len ? v.len : 1, sizeof(NmSym));
    for (int i = 0; i < v.len; i++) {
        arr[i] = *(NmSym *)v.data[i];
        free(v.data[i]);
    }
    qsort(arr, v.len, sizeof(NmSym), nm_cmp);
    for (int i = 0; i < v.len; i++) {
        if (arr[i].type == 'U' || arr[i].type == 'w') printf("%16s %c %s\n", "", arr[i].type, arr[i].name);
        else printf("%016llx %c %s\n", (unsigned long long)arr[i].value, arr[i].type, arr[i].name);
    }
    free(arr);
    vec_free(&v);
    return 0;
}

int nm_main(int argc, char **argv) {
    progname = "nm";
    int undef_only = 0, extern_only = 0, status = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "-u")) undef_only = 1;
        else if (!strcmp(argv[i], "-g")) extern_only = 1;
        else {
            fprintf(stderr, "usage: nm [-u] [-g] file...\n");
            return 1;
        }
    }
    const char *dflt[] = {"a.out"};
    char **files = i < argc ? argv + i : (char **)dflt;
    int nfiles = i < argc ? argc - i : 1;
    for (int k = 0; k < nfiles; k++) {
        size_t size;
        char *d = read_file(files[k], &size);
        if (!d) {
            fprintf(stderr, "nm: '%s': No such file\n", files[k]);
            status = 1;
            continue;
        }
        if (size >= 8 && !memcmp(d, "!<arch>\n", 8)) {
            ArList l = {0};
            ar_read(files[k], &l, 1);
            for (int m = 0; m < l.n; m++) status |= nm_object(l.m[m].name, l.m[m].data, l.m[m].size, 1, undef_only, extern_only);
        } else {
            status |= nm_object(files[k], d, size, nfiles > 1, undef_only, extern_only);
        }
        free(d);
    }
    return status;
}

static int size_object(const char *name, char *d, size_t size, int *header) {
    if (size < sizeof(Elf64_Ehdr) || memcmp(d, "\177ELF", 4)) {
        fprintf(stderr, "size: %s: file format not recognized\n", name);
        return 1;
    }
    Elf64_Ehdr *eh = (Elf64_Ehdr *)d;
    if (eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > size) return 1;
    Elf64_Shdr *sh = (Elf64_Shdr *)(d + eh->e_shoff);
    uint64_t text = 0, data = 0, bss = 0;
    for (int i = 0; i < eh->e_shnum; i++) {
        if (!(sh[i].sh_flags & SHF_ALLOC)) continue;
        if (sh[i].sh_type == SHT_NOBITS) bss += sh[i].sh_size;
        else if (sh[i].sh_flags & SHF_WRITE) data += sh[i].sh_size;
        else text += sh[i].sh_size;
    }
    if (!*header) {
        printf("   text\t   data\t    bss\t    dec\t    hex\tfilename\n");
        *header = 1;
    }
    uint64_t tot = text + data + bss;
    printf("%7llu\t%7llu\t%7llu\t%7llu\t%7llx\t%s\n", (unsigned long long)text, (unsigned long long)data,
           (unsigned long long)bss, (unsigned long long)tot, (unsigned long long)tot, name);
    return 0;
}

int size_main(int argc, char **argv) {
    progname = "size";
    int status = 0, header = 0;
    const char *dflt[] = {"a.out"};
    char **files = argc > 1 ? argv + 1 : (char **)dflt;
    int n = argc > 1 ? argc - 1 : 1;
    for (int k = 0; k < n; k++) {
        size_t size;
        char *d = read_file(files[k], &size);
        if (!d) {
            fprintf(stderr, "size: '%s': No such file\n", files[k]);
            status = 1;
            continue;
        }
        if (size >= 8 && !memcmp(d, "!<arch>\n", 8)) {
            ArList l = {0};
            ar_read(files[k], &l, 1);
            for (int m = 0; m < l.n; m++) {
                char *nm = aformat("%s (ex %s)", l.m[m].name, files[k]);
                status |= size_object(nm, l.m[m].data, l.m[m].size, &header);
            }
        } else {
            status |= size_object(files[k], d, size, &header);
        }
        free(d);
    }
    return status;
}
