/* main.c - the cc driver: options, then for each input file
 *     .c  -> preprocess, parse, generate assembly, assemble -> .o
 *     .S  -> preprocess, assemble -> .o           .s -> assemble -> .o
 *     .o, .a and anything else -> linker input
 * and finally link crt0.o + objects + libraries + libk36c.a into a static executable.
 * Everything runs inside this one process (no fork/exec of as and ld), which matters on
 * a slow emulator. Temporary objects go to $TMPDIR or /tmp and are removed afterwards.
 *
 * Paths: headers from <sysroot>/usr/include, start-up code and libraries from
 * <sysroot>/usr/lib, where sysroot is --sysroot=DIR, else $KCC_SYSROOT, else "" (the
 * running kern36 system). */
#include "cc.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

extern int gen_comments;

static Vec inputs;          /* source files and linker inputs, in order */
static Vec include_dirs, defines, lib_dirs, link_inputs, temp_files, sys_include_dirs, ld_extra;
static const char *output;
static const char *sysroot = "";
static int opt_c, opt_S, opt_E, opt_v, opt_nostdlib, opt_nostdinc, opt_nostartfiles, opt_syntax_only;
static int opt_gc = 1, opt_strip, opt_dump_tokens, opt_dump_ast;
static const char *opt_entry;
static uint64_t opt_text_base;
static const char *lang;    /* -x c / assembler / assembler-with-cpp, or NULL */

static void usage(FILE *f) {
    fprintf(f,
            "usage: cc [options] file...\n"
            "  -o FILE     write the output to FILE (default a.out, FILE.o, FILE.s)\n"
            "  -c          compile and assemble, do not link\n"
            "  -S          compile only: write assembly (.s)\n"
            "  -E          preprocess only, to standard output (or -o FILE)\n"
            "  -I DIR      add DIR to the include search path\n"
            "  -D NAME[=V] define a macro;  -U NAME  undefine it\n"
            "  -L DIR      add DIR to the library search path;  -lNAME  link libNAME.a\n"
            "  -Wall -Wextra  more warnings;  -w  no warnings;  -Werror  warnings are errors\n"
            "  -v          show each step and how long it took\n"
            "  -s          do not put a symbol table in the executable\n"
            "  -nostdlib   do not link crt0.o and libk36c.a; -nostartfiles: no crt0.o\n"
            "  -nostdinc   do not search the standard include directory\n"
            "  --dump-tokens, --dump-ast   show the tokens / the syntax tree (for learning)\n"
            "  --sysroot=DIR  use DIR/usr/include and DIR/usr/lib\n"
            "  accepted and ignored: -O* -g* -std=* -static -pipe -m64 -f* -W<other>\n"
            "Inputs: .c (C source), .s (assembly), .S (assembly with #directives), .o, .a\n"
            "See /usr/share/doc/cc.txt.\n");
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static const char *ext_of(const char *p) {
    const char *b = strrchr(p, '/');
    b = b ? b + 1 : p;
    const char *d = strrchr(b, '.');
    return d ? d : "";
}

/* foo/bar.c -> bar + ext */
static char *replace_ext(const char *p, const char *ext) {
    const char *b = strrchr(p, '/');
    b = b ? b + 1 : p;
    const char *d = strrchr(b, '.');
    size_t n = d ? (size_t)(d - b) : strlen(b);
    char *r = xmalloc(n + strlen(ext) + 1);
    memcpy(r, b, n);
    strcpy(r + n, ext);
    return r;
}

/* Temporary objects live in a private directory ($TMPDIR or /tmp, ccXXXXXX) and are
 * named after their source file, so linker messages say "util.o", not "ccQ3x9.o". */
static char *temp_dir;

static char *temp_object(const char *src) {
    if (!temp_dir) {
        const char *dir = getenv("TMPDIR");
        if (!dir || !*dir) dir = "/tmp";
        temp_dir = xmalloc(strlen(dir) + 16);
        sprintf(temp_dir, "%s/ccXXXXXX", dir);
        if (!mkdtemp(temp_dir)) fatal("cannot create a temporary directory in %s", dir);
    }
    char *base = replace_ext(src, "");
    char *n = xmalloc(strlen(temp_dir) + strlen(base) + 32);
    sprintf(n, "%s/%s.o", temp_dir, base);
    for (int k = 2; access(n, F_OK) == 0; k++) sprintf(n, "%s/%s-%d.o", temp_dir, base, k);
    free(base);
    vec_push(&temp_files, n);
    return n;
}

static void cleanup(void) {
    for (int i = 0; i < temp_files.len; i++) unlink(temp_files.data[i]);
    if (temp_dir) rmdir(temp_dir);
}

static void setup_pp(void) {
    pp_init();
    for (int i = 0; i < include_dirs.len; i++) pp_add_include(include_dirs.data[i], 0);
    for (int i = 0; i < sys_include_dirs.len; i++) pp_add_include(sys_include_dirs.data[i], 1);
    if (!opt_nostdinc) {
        char *d = xmalloc(strlen(sysroot) + 16);
        sprintf(d, "%s/usr/include", sysroot);
        pp_add_include(d, 1);
    }
    for (int i = 0; i < defines.len; i++) {
        char *d = defines.data[i];
        if (d[0] == 'D') pp_define(d + 1);
        else pp_undef(d + 1);
    }
}

static int write_or_stdout(const char *path, const char *p, size_t n) {
    if (!path || !strcmp(path, "-")) {
        fwrite(p, 1, n, stdout);
        fflush(stdout);
        return 0;
    }
    if (write_file(path, p, n) < 0) {
        fprintf(stderr, "cc: cannot write %s\n", path);
        return -1;
    }
    return 0;
}

/* Compile (or assemble) one input; returns 0 on success. obj_out: where to put the object. */
static int compile_one(const char *path, const char *obj_out) {
    const char *ext = ext_of(path);
    int is_c = !strcmp(ext, ".c") || !strcmp(ext, ".i") || (lang && !strcmp(lang, "c"));
    int is_S = !strcmp(ext, ".S") || (lang && !strcmp(lang, "assembler-with-cpp"));
    int is_s = (!strcmp(ext, ".s") && !lang) || (lang && !strcmp(lang, "assembler"));
    if (!strcmp(ext, ".h") && !lang) is_c = 1;
    double t0 = now();
    nerrors = 0;
    StrBuf asmtext = {0};
    int rc = 0;
    if (is_s) {
        size_t len;
        char *src = read_file(path, &len);
        if (!src) {
            fprintf(stderr, "cc: error: %s: No such file or directory\n", path);
            return 1;
        }
        sb_add(&asmtext, src, len);
        free(src);
    } else {
        setup_pp();
        lex_asm_mode = pp_asm_mode = is_S;
        if (is_S) pp_define("__ASSEMBLER__");
        SrcFile *sf;
        Token *tok = tokenize_file(path, &sf);
        if (!tok) {
            fprintf(stderr, "cc: error: %s: No such file or directory\n", path);
            arena_release();
            return 1;
        }
        tok = preprocess(tok);
        double t1 = now();
        if (opt_v) fprintf(stderr, "cc: %s: preprocessed in %.3fs\n", path, t1 - t0);
        if (opt_E) {
            if (!nerrors) {
                FILE *f = stdout;
                if (output && strcmp(output, "-")) {
                    f = fopen(output, "w");
                    if (!f) {
                        fprintf(stderr, "cc: cannot write %s\n", output);
                        arena_release();
                        return 1;
                    }
                }
                pp_print(f, tok);
                if (f != stdout) fclose(f);
                else fflush(stdout);
            }
            rc = nerrors ? 1 : 0;
            arena_release();
            return rc;
        }
        if (opt_dump_tokens && is_c) {
            convert_tokens(tok);
            dump_tokens(stdout, tok);
            fflush(stdout);
            rc = nerrors ? 1 : 0;
            arena_release();
            return rc;
        }
        if (is_S) {
            /* assembly with C preprocessing: print the tokens back as text */
            StrBuf b = {0};
            for (Token *t = tok; t && t->kind != TK_EOF; t = t->next) {
                if (t->bol && b.len) sb_putc(&b, '\n');
                else if (t->space) sb_putc(&b, ' ');
                sb_add(&b, t->loc, t->len);
            }
            sb_putc(&b, '\n');
            sb_add(&asmtext, b.p, b.len);
            sb_free(&b);
            if (nerrors) rc = 1;
        } else if (is_c) {
            convert_tokens(tok);
            Obj *prog = parse(tok);
            double t2 = now();
            if (opt_v) fprintf(stderr, "cc: %s: parsed in %.3fs (%lu KB of memory)\n", path, t2 - t1,
                               (unsigned long)(arena_bytes() / 1024));
            if (nerrors) {
                rc = 1;
            } else if (opt_dump_ast) {
                dump_ast(stdout, prog);
                fflush(stdout);
                arena_release();
                return 0;
            } else if (!opt_syntax_only) {
                gen_comments = opt_S;
                codegen(prog, &asmtext, path);
                if (nerrors) rc = 1;
                if (opt_v) fprintf(stderr, "cc: %s: code generated in %.3fs (%lu KB of assembly)\n", path,
                                   now() - t2, (unsigned long)(asmtext.len / 1024));
            }
        } else {
            fprintf(stderr, "cc: error: %s: unknown file type\n", path);
            rc = 1;
        }
    }
    if (rc || opt_syntax_only) {
        sb_free(&asmtext);
        arena_release();
        return rc;
    }
    if (opt_S) {
        char *out = output ? xstrdup(output) : replace_ext(path, ".s");
        rc = write_or_stdout(out, asmtext.p, asmtext.len) < 0;
        sb_free(&asmtext);
        arena_release();
        return rc;
    }
    double t3 = now();
    StrBuf obj = {0};
    char *srcname = is_s ? xstrdup(path) : replace_ext(path, ".s");
    int errs = assemble(asmtext.p ? asmtext.p : "", asmtext.len, srcname, &obj);
    free(srcname);
    sb_free(&asmtext);
    arena_release();
    if (errs) {
        if (!is_s && !is_S) fprintf(stderr, "cc: internal error: the generated assembly did not assemble\n");
        sb_free(&obj);
        return 1;
    }
    if (opt_v) fprintf(stderr, "cc: %s: assembled in %.3fs (%lu bytes of object)\n", path, now() - t3,
                       (unsigned long)obj.len);
    rc = write_file(obj_out, obj.p, obj.len) < 0;
    if (rc) fprintf(stderr, "cc: cannot write %s\n", obj_out);
    sb_free(&obj);
    return rc;
}

static char *find_lib(const char *name) {
    for (int i = 0; i < lib_dirs.len; i++) {
        char *p = xmalloc(strlen(lib_dirs.data[i]) + strlen(name) + 8);
        sprintf(p, "%s/lib%s.a", (char *)lib_dirs.data[i], name);
        struct stat st;
        if (stat(p, &st) == 0) return p;
        free(p);
    }
    return NULL;
}

static char *sys_path(const char *rel) {
    char *p = xmalloc(strlen(sysroot) + strlen(rel) + 2);
    sprintf(p, "%s%s", sysroot, rel);
    return p;
}

static int need_arg(int *i, int argc, char **argv, const char *opt, char **val) {
    size_t n = strlen(opt);
    if (!strncmp(argv[*i], opt, n)) {
        if (argv[*i][n]) {
            *val = argv[*i] + n;
            return 1;
        }
        if (*i + 1 >= argc) fatal("missing argument to '%s'", opt);
        *val = argv[++*i];
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *b = strrchr(argv[0], '/');
    b = b ? b + 1 : argv[0];
    if (!strcmp(b, "as")) return as_main(argc, argv);
    if (!strcmp(b, "ld")) return ld_main(argc, argv);
    if (!strcmp(b, "ar")) return ar_main(argc, argv);
    if (!strcmp(b, "nm")) return nm_main(argc, argv);
    if (!strcmp(b, "size")) return size_main(argc, argv);
    progname = "cc";
    const char *env = getenv("KCC_SYSROOT");
    if (env) sysroot = env;
    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        char *a = argv[i], *v;
        if (a[0] != '-' || !a[1]) {
            if (lang) {
                char *tagged = xmalloc(strlen(a) + strlen(lang) + 3);
                sprintf(tagged, "%s\001%s", a, lang);
                vec_push(&inputs, tagged);
            } else {
                vec_push(&inputs, a);
            }
            continue;
        }
        if (!strcmp(a, "-c")) opt_c = 1;
        else if (!strcmp(a, "-S")) opt_S = 1;
        else if (!strcmp(a, "-E")) opt_E = 1;
        else if (!strcmp(a, "-v")) opt_v = 1;
        else if (!strcmp(a, "-s")) opt_strip = 1;
        else if (!strcmp(a, "-w")) opt_w = 1;
        else if (!strcmp(a, "-Wall")) opt_wall = 1;
        else if (!strcmp(a, "-Wextra")) opt_wextra = 1;
        else if (!strcmp(a, "-Werror")) opt_werror = 1;
        else if (!strcmp(a, "-fsyntax-only")) opt_syntax_only = 1;
        else if (!strcmp(a, "--dump-tokens")) opt_dump_tokens = opt_syntax_only = 1;
        else if (!strcmp(a, "--dump-ast")) opt_dump_ast = opt_syntax_only = 1;
        else if (!strcmp(a, "-fcommon")) opt_fcommon = 1;
        else if (!strcmp(a, "-fno-common")) opt_fcommon = 0;
        else if (!strcmp(a, "-nostdlib")) opt_nostdlib = 1;
        else if (!strcmp(a, "-nostartfiles")) opt_nostartfiles = 1;
        else if (!strcmp(a, "-nostdinc")) opt_nostdinc = 1;
        else if (!strcmp(a, "--help") || !strcmp(a, "-help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(a, "--version") || !strcmp(a, "-dumpversion")) {
            printf("kern36 cc 1.0 (C11 subset, x86-64 System V ABI, static ELF)\n");
            return 0;
        } else if (!strcmp(a, "-dumpmachine")) {
            printf("x86_64-kern36\n");
            return 0;
        } else if (!strncmp(a, "--sysroot=", 10)) sysroot = a + 10;
        else if (need_arg(&i, argc, argv, "-o", &v)) output = v;
        else if (need_arg(&i, argc, argv, "-I", &v)) vec_push(&include_dirs, v);
        else if (need_arg(&i, argc, argv, "-isystem", &v)) vec_push(&sys_include_dirs, v);
        else if (need_arg(&i, argc, argv, "-idirafter", &v)) vec_push(&sys_include_dirs, v);
        else if (need_arg(&i, argc, argv, "-iquote", &v)) vec_push(&include_dirs, v);
        else if (need_arg(&i, argc, argv, "-D", &v)) {
            char *d = xmalloc(strlen(v) + 2);
            sprintf(d, "D%s", v);
            vec_push(&defines, d);
        } else if (need_arg(&i, argc, argv, "-U", &v)) {
            char *d = xmalloc(strlen(v) + 2);
            sprintf(d, "U%s", v);
            vec_push(&defines, d);
        } else if (need_arg(&i, argc, argv, "-L", &v)) vec_push(&lib_dirs, v);
        else if (need_arg(&i, argc, argv, "-l", &v)) {
            char *d = xmalloc(strlen(v) + 3);
            sprintf(d, "-l%s", v);
            vec_push(&inputs, d);
        } else if (need_arg(&i, argc, argv, "-x", &v)) {
            lang = !strcmp(v, "none") ? NULL : v;
        } else if (!strncmp(a, "-Wl,", 4)) {
            char *s = xstrdup(a + 4);
            for (char *p = strtok(s, ","); p; p = strtok(NULL, ",")) {
                if (!strcmp(p, "--gc-sections")) opt_gc = 1;
                else if (!strcmp(p, "--no-gc-sections")) opt_gc = 0;
                else if (!strcmp(p, "-s")) opt_strip = 1;
                else if (!strncmp(p, "-Ttext-segment=", 15)) opt_text_base = strtoull(p + 15, NULL, 0);
                else if (!strncmp(p, "--entry=", 8)) opt_entry = p + 8;
                else vec_push(&ld_extra, p);
            }
        } else if (!strcmp(a, "-e") && i + 1 < argc) opt_entry = argv[++i];
        else if (!strncmp(a, "-O", 2) || !strncmp(a, "-g", 2) || !strncmp(a, "-std=", 5) || !strcmp(a, "-static") || !strcmp(a, "-pthread") ||
                 !strcmp(a, "-pipe") || !strncmp(a, "-m", 2) || !strncmp(a, "-f", 2) || !strncmp(a, "-W", 2) ||
                 !strcmp(a, "-no-pie") || !strcmp(a, "-ansi") || !strcmp(a, "-pedantic") || !strcmp(a, "-MMD") ||
                 !strcmp(a, "-MD") || !strcmp(a, "-MP") || !strcmp(a, "-ffreestanding"))
            ;
        else if (!strcmp(a, "-MF") || !strcmp(a, "-MT") || !strcmp(a, "-MQ")) i++;
        else if (!strcmp(a, "-")) vec_push(&inputs, a);
        else {
            fprintf(stderr, "cc: error: unrecognized option '%s' (try --help)\n", a);
            return 1;
        }
    }
    if (!inputs.len) {
        fprintf(stderr, "cc: fatal error: no input files\n");
        return 1;
    }
    int nsrc = 0;
    for (int i = 0; i < inputs.len; i++) {
        char *in = inputs.data[i];
        if (in[0] == '-' && in[1] == 'l') continue;
        const char *e = ext_of(in);
        if (strchr(in, '\001') || !strcmp(e, ".c") || !strcmp(e, ".s") || !strcmp(e, ".S") || !strcmp(e, ".i")) nsrc++;
    }
    if (output && (opt_c || opt_S || opt_E) && nsrc > 1) {
        fprintf(stderr, "cc: fatal error: cannot specify '-o' with '-c', '-S' or '-E' with multiple files\n");
        return 1;
    }
    atexit(cleanup);
    char *ld = xmalloc(strlen(sysroot) + 16);
    sprintf(ld, "%s/usr/lib", sysroot);
    vec_push(&lib_dirs, ld);
    vec_push(&lib_dirs, sys_path("/lib"));
    int failed = 0;
    double tstart = now();
    for (int i = 0; i < inputs.len; i++) {
        char *in = inputs.data[i];
        if (in[0] == '-' && in[1] == 'l') {
            if (opt_c || opt_S || opt_E) continue;
            char *p = find_lib(in + 2);
            /* these are separate libraries on Linux and part of libc here: accept the habit */
            static const char *const in_libc[] = { "pthread", "m", "rt", "dl", "util", "c", 0 };
            for (int k = 0; !p && in_libc[k]; k++)
                if (!strcmp(in + 2, in_libc[k])) p = "";
            if (p && !*p) continue;
            if (!p) {
                fprintf(stderr, "cc: error: cannot find -l%s\n", in + 2);
                failed = 1;
                continue;
            }
            vec_push(&link_inputs, p);
            continue;
        }
        char *tag = strchr(in, '\001');
        if (tag) {
            *tag = 0;
            lang = tag + 1;
        } else {
            lang = NULL;
        }
        const char *e = ext_of(in);
        int is_src = tag || !strcmp(e, ".c") || !strcmp(e, ".s") || !strcmp(e, ".S") || !strcmp(e, ".i") ||
                     (!strcmp(in, "-") && opt_E);
        if (!is_src) {
            if (opt_c || opt_S || opt_E) {
                /* gcc ignores linker inputs when not linking */
                continue;
            }
            if (access(in, R_OK) < 0) {
                fprintf(stderr, "cc: error: %s: No such file or directory\n", in);
                failed = 1;
                continue;
            }
            vec_push(&link_inputs, in);
            continue;
        }
        if (opt_E || opt_S) {
            failed |= compile_one(in, NULL);
            continue;
        }
        char *obj;
        if (opt_c) obj = output ? xstrdup(output) : replace_ext(in, ".o");
        else {
            obj = temp_object(in);
            /* reserve the name now, so a second source with the same name gets another */
            write_file(obj, "", 0);
        }
        if (compile_one(in, obj)) {
            failed = 1;
            if (opt_c) unlink(obj);
            continue;
        }
        vec_push(&link_inputs, obj);
    }
    if (failed) return 1;
    if (opt_c || opt_S || opt_E || opt_syntax_only) return 0;
    /* link */
    LinkOptions lo;
    memset(&lo, 0, sizeof lo);
    lo.output = output ? output : "a.out";
    lo.gc_sections = opt_gc;
    lo.verbose = opt_v > 1;
    lo.print_map = opt_strip;
    lo.entry = opt_entry;
    lo.text_base = opt_text_base;
    if (!opt_nostdlib && !opt_nostartfiles) {
        char *crt = sys_path("/usr/lib/crt0.o");
        if (access(crt, R_OK) < 0) {
            fprintf(stderr, "cc: error: cannot find the start-up file %s\n", crt);
            return 1;
        }
        vec_push(&lo.inputs, crt);
    }
    for (int i = 0; i < link_inputs.len; i++) vec_push(&lo.inputs, link_inputs.data[i]);
    if (!opt_nostdlib) {
        char *libc = find_lib("k36c");
        if (!libc) {
            fprintf(stderr, "cc: error: cannot find the C library (libk36c.a) in %s/usr/lib\n", sysroot);
            return 1;
        }
        vec_push(&lo.inputs, libc);
    }
    double tl = now();
    int r = link_files(&lo);
    if (opt_v) {
        fprintf(stderr, "cc: linked %s in %.3fs\n", lo.output, now() - tl);
        fprintf(stderr, "cc: total %.3fs\n", now() - tstart);
    }
    return r ? 1 : 0;
}
