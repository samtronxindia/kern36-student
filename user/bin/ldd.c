/* ldd - say which shared libraries a program needs.   ldd [-v] FILE...
 * kern36 has no dynamic loader: every kern36 program is a statically linked ELF executable
 * (the C library is copied into it by the linker), and the kernel's execve refuses programs
 * with a PT_INTERP segment (kernel/proc/exec.c). So for a kern36 program ldd prints
 * "statically linked". For an ELF file that does have a dynamic section (a program built on
 * Linux, say) it lists the DT_NEEDED entries and the requested interpreter exactly as they
 * are written in the file, without looking for the libraries anywhere, and says that kern36
 * cannot run it. Unlike GNU ldd it never runs the program. -v also prints DT_SONAME,
 * DT_RPATH and DT_RUNPATH entries. Exit status: 0 if every FILE was a readable ELF file,
 * 1 otherwise. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <err.h>
#include "elfread.h"

static int verbose;

static const char *dstr(const char *str, size_t strsz, uint64_t off) {
    if (!str || off >= strsz || !memchr(str + off, 0, strsz - off)) return "(bad string offset)";
    return str + off;
}

static int ldd_one(const char *path, int header) {
    struct elf_file ef;
    char emsg[160];
    int r = elf_open(path, &ef, emsg, sizeof emsg);
    if (r < 0) { warnx("%s: %s", path, emsg); elf_close(&ef); return 1; }
    if (header) printf("%s:\n", path);
    if (r == 2) { printf("\tnot an ELF file\n"); elf_close(&ef); return 1; }
    if (r == 1) {
        printf("\tnot a dynamic executable (%s ELF file; kern36 runs only 64-bit little-endian x86-64 programs)\n",
               ef.cls == ELFCLASS32 ? "32-bit" : ef.le ? "unknown class of" : "big-endian");
        elf_close(&ef);
        return 0;
    }
    const Elf64_Ehdr *eh = ef.eh;
    const char *interp = NULL;
    for (unsigned i = 0; ef.ph && i < eh->e_phnum; i++) {
        const Elf64_Phdr *p = &ef.ph[i];
        if (p->p_type == PT_INTERP && p->p_offset < ef.size && p->p_filesz <= ef.size - p->p_offset &&
            p->p_filesz > 0 && memchr(ef.data + p->p_offset, 0, p->p_filesz))
            interp = (const char *)ef.data + p->p_offset;
    }
    const Elf64_Dyn *dyn;
    size_t ndyn, strsz;
    const char *str;
    int has_dyn = elf_dynamic(&ef, &dyn, &ndyn, &str, &strsz);
    if (eh->e_type == ET_REL) {
        printf("\tnot a dynamic executable (a relocatable object file: link it first)\n");
    } else if (eh->e_type == ET_CORE) {
        printf("\tnot a dynamic executable (a core dump)\n");
    } else if (!has_dyn && !interp) {
        if (eh->e_type == ET_EXEC) printf("\tstatically linked\n");
        else printf("\tstatically linked (position-independent; kern36 cannot run ET_DYN files)\n");
    } else {
        int needed = 0;
        for (size_t i = 0; has_dyn && i < ndyn && dyn[i].d_tag != DT_NULL; i++) {
            const Elf64_Dyn *d = &dyn[i];
            if (d->d_tag == DT_NEEDED) {
                printf("\t%s (needed)\n", dstr(str, strsz, d->d_val));
                needed++;
            } else if (verbose && d->d_tag == DT_SONAME) {
                printf("\tsoname: %s\n", dstr(str, strsz, d->d_val));
            } else if (verbose && (d->d_tag == DT_RPATH || d->d_tag == DT_RUNPATH)) {
                printf("\t%s: %s\n", d->d_tag == DT_RPATH ? "rpath" : "runpath", dstr(str, strsz, d->d_val));
            }
        }
        if (interp) printf("\t%s (program interpreter)\n", interp);
        if (!needed && !interp) printf("\tno libraries needed (static-pie)\n");
        if (eh->e_machine != EM_X86_64)
            printf("\tkern36 cannot run this file: it is for %s, not x86-64\n", elf_machine_name(eh->e_machine));
        else if (eh->e_type == ET_DYN && !interp && eh->e_entry == 0)
            printf("\tthis is a shared library; kern36 has no dynamic loader to use it\n");
        else
            printf("\tkern36 cannot run this program: it has no dynamic loader and does not load shared libraries\n");
    }
    elf_close(&ef);
    return 0;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "v")) != -1) {
        if (c == 'v') verbose = 1;
        else { fprintf(stderr, "usage: ldd [-v] FILE...\n"); return 2; }
    }
    if (optind >= argc) { fprintf(stderr, "usage: ldd [-v] FILE...\n"); return 2; }
    int status = 0;
    for (int i = optind; i < argc; i++) status |= ldd_one(argv[i], argc - optind > 1);
    return status;
}
