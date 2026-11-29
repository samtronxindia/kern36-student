/* file - guess what kind of data a file holds.   file [-b] [-L] FILE...
 * Looks at the file type from lstat(2) first (directory, symbolic link, device, FIFO,
 * socket), then at the first bytes of a regular file and matches them against a small
 * built-in table of "magic numbers": ELF programs and objects (class, type, machine,
 * statically or dynamically linked, stripped or not), K36FS filesystem images, kern36
 * packages (.k36pkg), ar archives (.a libraries), gzip, tar, zip, PNG, PDF, GPT/MBR disk
 * images and FAT boot sectors. Anything else is classified as a script (#! line), text
 * (ASCII or UTF-8, CRLF line ends, escape sequences) or "data".
 * -b: do not print the file name.  -L: follow symbolic links.
 * Unlike GNU file there is no magic database (/usr/share/misc/magic): the tests are in
 * this source file, in the order they are tried. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <err.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "elfread.h"

#define HEAD 65536

static int brief, follow;

static uint16_t get16(const unsigned char *p, int le) { return le ? (uint16_t)(p[0] | p[1] << 8) : (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const unsigned char *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }

/* ---- ELF ---- */
static void describe_elf(const char *path, char *out, size_t cap) {
    struct elf_file ef;
    char emsg[160];
    int r = elf_open(path, &ef, emsg, sizeof emsg);
    if (r < 0 && !ef.data) { snprintf(out, cap, "ELF, unreadable (%s)", emsg); return; }
    const unsigned char *d = ef.data;
    int le = d[EI_DATA] == ELFDATA2LSB;
    const char *cls = d[EI_CLASS] == ELFCLASS64 ? "64-bit" : d[EI_CLASS] == ELFCLASS32 ? "32-bit" : "unknown-class";
    unsigned type = ef.size >= 20 ? get16(d + 16, le) : 0, mach = ef.size >= 20 ? get16(d + 18, le) : 0;
    int n = snprintf(out, cap, "ELF %s %s ", cls, le ? "LSB" : "MSB");
    if (r < 0) {   /* a 64-bit file with a broken header table */
        snprintf(out + n, cap - (size_t)n, "file, %s, damaged (%s)", elf_machine_name(mach), emsg);
        elf_close(&ef);
        return;
    }
    const char *kind = type == ET_REL ? "relocatable" : type == ET_EXEC ? "executable" :
                       type == ET_CORE ? "core file" : type == ET_DYN ? "shared object" : "unknown type";
    if (r == 1) {  /* not parsed further */
        snprintf(out + n, cap - (size_t)n, "%s, %s", kind, elf_machine_name(mach));
        elf_close(&ef);
        return;
    }
    const Elf64_Ehdr *eh = ef.eh;
    int interp = 0, dynamic = 0;
    const char *ipath = NULL;
    for (unsigned i = 0; ef.ph && i < eh->e_phnum; i++) {
        const Elf64_Phdr *p = &ef.ph[i];
        if (p->p_type == PT_DYNAMIC) dynamic = 1;
        if (p->p_type == PT_INTERP) {
            interp = 1;
            if (p->p_offset < ef.size && p->p_filesz && p->p_filesz <= ef.size - p->p_offset &&
                memchr(d + p->p_offset, 0, p->p_filesz))
                ipath = (const char *)d + p->p_offset;
        }
    }
    if (type == ET_DYN && interp) kind = "pie executable";
    else if (type == ET_DYN && eh->e_entry && !interp) kind = "static-pie executable";
    int symtab = 0, debug = 0;
    for (unsigned i = 0; ef.sh && i < eh->e_shnum; i++) {
        if (ef.sh[i].sh_type == SHT_SYMTAB) symtab = 1;
        if (!strcmp(elf_section_name(&ef, &ef.sh[i]), ".debug_info")) debug = 1;
    }
    n += snprintf(out + n, cap - (size_t)n, "%s, %s, version %u", kind, elf_machine_name(mach), eh->e_version);
    if (type == ET_EXEC || type == ET_DYN) {
        if (interp) n += snprintf(out + n, cap - (size_t)n, ", dynamically linked, interpreter %s", ipath ? ipath : "?");
        else if (dynamic) n += snprintf(out + n, cap - (size_t)n, ", static-pie linked");
        else n += snprintf(out + n, cap - (size_t)n, ", statically linked");
    }
    if ((size_t)n < cap && type != ET_CORE)
        n += snprintf(out + n, cap - (size_t)n, "%s, %s", debug ? ", with debug_info" : "", symtab ? "not stripped" : "stripped");
    if ((size_t)n < cap && type == ET_EXEC && mach == EM_X86_64 && !interp && !dynamic)
        snprintf(out + n, cap - (size_t)n, " (kern36 can run it)");
    elf_close(&ef);
}

/* ---- text ---- */
static void describe_text(const unsigned char *b, size_t n, char *out, size_t cap) {
    int utf8 = 0, crlf = 0, esc = 0, lf = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = b[i];
        if (c == 0x1b) { esc = 1; continue; }
        if (c == '\n') { lf = 1; if (i && b[i - 1] == '\r') crlf = 1; continue; }
        if (c == '\t' || c == '\r' || c == '\f' || c == '\b' || c == 7 || c == 0x0b) continue;
        if (c >= 0x20 && c < 0x7f) continue;
        if (c >= 0xc2 && c <= 0xf4) {          /* a UTF-8 sequence? (a cut-off one at the end is fine) */
            int len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2, ok = 1;
            for (int k = 1; k < len && i + (size_t)k < n; k++) if ((b[i + (size_t)k] & 0xc0) != 0x80) ok = 0;
            if (ok) { utf8 = 1; i += (size_t)len - 1; continue; }
        }
        snprintf(out, cap, "data");
        return;
    }
    const char *what = "";
    if (n >= 2 && b[0] == '#' && b[1] == '!') {
        size_t e = 2;
        while (e < n && e < 200 && b[e] != '\n') e++;
        char line[200];
        size_t s = 2;
        while (s < e && b[s] == ' ') s++;
        size_t k = 0;
        while (s < e && b[s] != ' ' && b[s] != '\r' && k < sizeof line - 1) line[k++] = (char)b[s++];
        line[k] = 0;
        const char *base = strrchr(line, '/');
        base = base ? base + 1 : line;
        if (!strcmp(base, "env")) {          /* #!/usr/bin/env NAME */
            while (s < e && b[s] == ' ') s++;
            k = 0;
            while (s < e && b[s] != ' ' && b[s] != '\r' && k < sizeof line - 1) line[k++] = (char)b[s++];
            line[k] = 0;
            base = line;
        }
        snprintf(out, cap, "%s script, %s text executable", base, utf8 ? "UTF-8" : "ASCII");
        return;
    }
    if (memmem(b, n, "#include", 8) || memmem(b, n, "int main(", 9)) what = "C source, ";
    snprintf(out, cap, "%s%s text%s%s%s", what, utf8 ? "UTF-8" : "ASCII",
             crlf ? ", with CRLF line terminators" : "", esc ? ", with escape sequences" : "",
             lf || n == 0 ? "" : ", with no line terminators");
}

/* ---- the magic table ---- */
static int describe_magic(const unsigned char *b, size_t n, off_t size, char *out, size_t cap) {
    if (n >= 512 && !memcmp(b, "KFSB", 4)) {
        /* struct kfs_dsuper (fs/k36fs/kfs_disk.h): version 0x20, block_size 0x24,
         * block_count 0x28, state 0x3C (1 clean, 2 mounted), label 0x50 */
        char label[33];
        memcpy(label, b + 0x50, 32);
        label[32] = 0;
        for (char *p = label; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '?';
        uint32_t st = le32(b + 0x3c);
        snprintf(out, cap, "kern36 K36FS filesystem image, version %u, label \"%s\", %llu blocks of %u bytes, %s",
                 le32(b + 0x20), label, (unsigned long long)le64(b + 0x28), le32(b + 0x24),
                 st == 1 ? "clean" : st == 2 ? "mounted or not cleanly unmounted" : "unknown state");
        return 1;
    }
    if (n >= 32 && !memcmp(b, "K36PKG\r\n", 8)) {
        /* user/pkg/archive.c: version 8, control_len 16, n_entries 20, then the control text */
        uint32_t cl = le32(b + 16);
        char name[64] = "?", ver[64] = "?";
        if (cl <= n - 32) {
            char *ctl = strndup((const char *)b + 32, cl);
            for (char *l = ctl; l && *l;) {
                char *e = strchr(l, '\n');
                if (e) *e = 0;
                if (!strncmp(l, "Package: ", 9)) snprintf(name, sizeof name, "%s", l + 9);
                if (!strncmp(l, "Version: ", 9)) snprintf(ver, sizeof ver, "%s", l + 9);
                l = e ? e + 1 : NULL;
            }
            free(ctl);
        }
        snprintf(out, cap, "kern36 package (.k36pkg) format %u, %s %s, %u entries", le32(b + 8), name, ver, le32(b + 20));
        return 1;
    }
    if (n >= 8 && !memcmp(b, "!<arch>\n", 8)) { snprintf(out, cap, "ar archive (static library)"); return 1; }
    if (n >= 3 && b[0] == 0x1f && b[1] == 0x8b) {
        snprintf(out, cap, "gzip compressed data%s", b[2] == 8 ? ", deflate" : "");
        return 1;
    }
    if (n >= 263 && !memcmp(b + 257, "ustar", 5)) { snprintf(out, cap, "POSIX tar archive"); return 1; }
    if (n >= 4 && !memcmp(b, "PK\003\004", 4)) { snprintf(out, cap, "Zip archive data"); return 1; }
    if (n >= 24 && !memcmp(b, "\211PNG\r\n\032\n", 8)) {
        snprintf(out, cap, "PNG image data, %u x %u", (unsigned)(b[16] << 24 | b[17] << 16 | b[18] << 8 | b[19]),
                 (unsigned)(b[20] << 24 | b[21] << 16 | b[22] << 8 | b[23]));
        return 1;
    }
    if (n >= 5 && !memcmp(b, "%PDF-", 5)) { snprintf(out, cap, "PDF document"); return 1; }
    if (n >= 520 && !memcmp(b + 512, "EFI PART", 8)) {
        snprintf(out, cap, "disk image with a GPT partition table, %lld bytes", (long long)size);
        return 1;
    }
    if (n >= 512 && b[510] == 0x55 && b[511] == 0xaa) {
        if (!memcmp(b + 82, "FAT32   ", 8)) snprintf(out, cap, "FAT32 filesystem boot sector");
        else if (!memcmp(b + 54, "FAT12   ", 8) || !memcmp(b + 54, "FAT16   ", 8))
            snprintf(out, cap, "FAT%.2s filesystem boot sector", (const char *)b + 57);
        else snprintf(out, cap, "DOS/MBR boot sector");
        return 1;
    }
    return 0;
}

static int describe(const char *path, char *out, size_t cap) {
    struct stat st;
    if ((follow ? stat(path, &st) : lstat(path, &st)) < 0) {
        snprintf(out, cap, "cannot open (%s)", strerror(errno));
        return 1;
    }
    if (S_ISLNK(st.st_mode)) {
        char t[1024];
        ssize_t k = readlink(path, t, sizeof t - 1);
        if (k < 0) k = 0;
        t[k] = 0;
        struct stat ts;
        snprintf(out, cap, "%ssymbolic link to %s", stat(path, &ts) < 0 ? "broken " : "", t);
        return 0;
    }
    if (S_ISDIR(st.st_mode)) { snprintf(out, cap, "directory"); return 0; }
    if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
        snprintf(out, cap, "%s special (%u/%u)", S_ISCHR(st.st_mode) ? "character" : "block",
                 major(st.st_rdev), minor(st.st_rdev));
        return 0;
    }
    if (S_ISFIFO(st.st_mode)) { snprintf(out, cap, "fifo (named pipe)"); return 0; }
    if (S_ISSOCK(st.st_mode)) { snprintf(out, cap, "socket"); return 0; }
    if (st.st_size == 0) { snprintf(out, cap, "empty"); return 0; }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { snprintf(out, cap, "cannot open (%s)", strerror(errno)); return 1; }
    unsigned char *b = malloc(HEAD);
    if (!b) errx(1, "out of memory");
    size_t n = 0;
    while (n < HEAD) {
        ssize_t r = read(fd, b + n, HEAD - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd);
    if (n >= 4 && !memcmp(b, "\177ELF", 4)) describe_elf(path, out, cap);
    else if (!describe_magic(b, n, st.st_size, out, cap)) describe_text(b, n, out, cap);
    free(b);
    return 0;
}

static void usage(FILE *f) { fprintf(f, "usage: file [-b] [-L] [-h] FILE...\n"); }

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--help")) { usage(stdout); return 0; }
    int c;
    while ((c = getopt(argc, argv, "bLh")) != -1) {
        if (c == 'b') brief = 1;
        else if (c == 'L') follow = 1;
        else if (c == 'h') follow = 0;
        else { usage(stderr); return 2; }
    }
    if (optind >= argc) { usage(stderr); return 2; }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        char d[512];
        status |= describe(argv[i], d, sizeof d);
        if (brief) printf("%s\n", d);
        else printf("%s: %s\n", argv[i], d);
    }
    return status;
}
