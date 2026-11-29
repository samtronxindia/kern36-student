/* Shell file, text and disk commands, built on the VFS API (kernel/include/kernel/vfs.h).
 *
 * Conventions: output through sh_printf/sh_write (so `> file` works), errors through
 * sh_err/sh_perror in GNU style ("cat: /nope: No such file or directory"). Large data moves
 * in bounded chunks (IO_CHUNK) and loops poll sh_interrupted() so Ctrl+C stops them. Path
 * buffers are heap allocated: the kernel stack is 64 KiB and rm -r / cp -r / du recurse. */
#include <kernel/shell_internal.h>
#include <kernel/block.h>
#include <kernel/console.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/vfs.h>
#include <k36fs.h>

#define IO_CHUNK (64u * 1024)

/* ---- small helpers ------------------------------------------------------------- */

static int join(char *out, const char *dir, const char *name) {
    size_t dl = strlen(dir);
    int n = ksnprintf(out, VFS_PATH_MAX, "%s%s%s", dir, dl && dir[dl - 1] == '/' ? "" : "/", name);
    return n >= VFS_PATH_MAX ? -VFS_ENAMETOOLONG : 0;
}

/* Last component of p (trailing slashes ignored); "/" for the root. */
static void base_name(const char *p, char *out, size_t cap) {
    size_t e = strlen(p);
    while (e > 1 && p[e - 1] == '/') e--;
    size_t s = e;
    while (s > 0 && p[s - 1] != '/') s--;
    if (e == 1 && p[0] == '/') { strlcpy(out, "/", cap); return; }
    size_t n = e - s < cap - 1 ? e - s : cap - 1;
    memcpy(out, p + s, n);
    out[n] = 0;
}

/* Directory part of p: "a/b" -> "a", "b" -> ".", "/b" -> "/". */
static void dir_name(const char *p, char *out, size_t cap) {
    size_t e = strlen(p);
    while (e > 1 && p[e - 1] == '/') e--;
    while (e > 0 && p[e - 1] != '/') e--;
    if (e == 0) { strlcpy(out, ".", cap); return; }
    while (e > 1 && p[e - 1] == '/') e--;
    size_t n = e < cap - 1 ? e : cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
}

static int is_dot_or_dotdot(const char *n) {
    return n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]));
}

static char *path_alloc(void) { return kmalloc(VFS_PATH_MAX); }

/* Names in a directory (without . and ..), heap allocated. */
struct namelist { char **v; int n, cap; };

static void names_free(struct namelist *l) {
    for (int i = 0; i < l->n; i++) kfree(l->v[i]);
    kfree(l->v);
    l->v = 0; l->n = l->cap = 0;
}

static int names_add(struct namelist *l, const char *s) {
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 32;
        char **nv = kmalloc((size_t)nc * sizeof *nv);
        if (!nv) return -VFS_ENOMEM;
        if (l->n) memcpy(nv, l->v, (size_t)l->n * sizeof *nv);
        kfree(l->v);
        l->v = nv; l->cap = nc;
    }
    size_t n = strlen(s);
    char *c = kmalloc(n + 1);
    if (!c) return -VFS_ENOMEM;
    memcpy(c, s, n + 1);
    l->v[l->n++] = c;
    return 0;
}

static void sort_strings(char **v, int n) {
    for (int gap = n / 2; gap > 0; gap /= 2) /* Shell sort: small, no recursion */
        for (int i = gap; i < n; i++)
            for (int j = i - gap; j >= 0 && strcmp(v[j], v[j + gap]) > 0; j -= gap) {
                char *t = v[j]; v[j] = v[j + gap]; v[j + gap] = t;
            }
}

static int list_dir(const char *path, int all, struct namelist *l) {
    memset(l, 0, sizeof *l);
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!de) return -VFS_ENOMEM;
    int fd = vfs_opendir(path), r = 0;
    if (fd < 0) { kfree(de); return fd; }
    while ((r = vfs_readdir(fd, de)) > 0) {
        if (is_dot_or_dotdot(de->name) && all < 2) continue;
        if (de->name[0] == '.' && !all) continue;
        if ((r = names_add(l, de->name)) < 0) break;
    }
    vfs_closedir(fd);
    kfree(de);
    if (r < 0) { names_free(l); return r; }
    sort_strings(l->v, l->n);
    return 0;
}

static void mode_string(uint32_t mode, char *s) {
    s[0] = VFS_S_ISDIR(mode) ? 'd' : VFS_S_ISLNK(mode) ? 'l' : VFS_S_ISREG(mode) ? '-' :
           VFS_S_ISCHR(mode) ? 'c' : VFS_S_ISBLK(mode) ? 'b' :
           (mode & VFS_S_IFMT) == VFS_S_IFIFO ? 'p' : '?';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) s[1 + i] = (mode & (0400u >> i)) ? rwx[i] : '-';
    s[10] = 0;
}

static const char *type_name(uint32_t mode) {
    if (VFS_S_ISDIR(mode)) return "directory";
    if (VFS_S_ISLNK(mode)) return "symbolic link";
    if (VFS_S_ISREG(mode)) return "regular file";
    if (VFS_S_ISCHR(mode)) return "character special file";
    if (VFS_S_ISBLK(mode)) return "block special file";
    return "unknown";
}

static void color_on(uint32_t mode) {
    if (!sh_out_is_console()) return;
    if (VFS_S_ISDIR(mode)) sh_puts("\x1b[94m");
    else if (VFS_S_ISLNK(mode)) sh_puts("\x1b[96m");
    else if (VFS_S_ISCHR(mode) || VFS_S_ISBLK(mode)) sh_puts("\x1b[93m");
    else if (mode & 0111) sh_puts("\x1b[92m");
}
static void color_off(uint32_t mode) {
    if (sh_out_is_console() && (VFS_S_ISDIR(mode) || VFS_S_ISLNK(mode) || VFS_S_ISCHR(mode) ||
                                VFS_S_ISBLK(mode) || (mode & 0111))) sh_puts("\x1b[0m");
}

static int interrupted_msg(const char *cmd) { return sh_interrupted_msg(cmd); }

/* ---- ls -------------------------------------------------------------------------- */

struct ls_ent { char *name; char *path; struct vfs_stat st; int ok; };

static int digits(uint64_t v) { int d = 1; while (v >= 10) { v /= 10; d++; } return d; }

static void ls_long(struct ls_ent *e, int n, int show_total) {
    int wl = 1, ws = 1;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        if (!e[i].ok) continue;
        if (digits(e[i].st.nlink) > wl) wl = digits(e[i].st.nlink);
        if (digits(e[i].st.size) > ws) ws = digits(e[i].st.size);
        if ((VFS_S_ISCHR(e[i].st.mode) || VFS_S_ISBLK(e[i].st.mode)) && ws < 8) ws = 8;
        total += e[i].st.blocks * e[i].st.blksize / 1024;
    }
    if (show_total) sh_printf("total %lu\n", total);
    char *link = path_alloc();
    for (int i = 0; i < n && !sh_interrupted(); i++) {
        if (!e[i].ok) continue;
        char ms[11], tm[32];
        mode_string(e[i].st.mode, ms);
        sh_fmt_time(e[i].st.mtime_ns, tm, sizeof tm, 0);
        if (VFS_S_ISCHR(e[i].st.mode) || VFS_S_ISBLK(e[i].st.mode)) {
            char dev[24];   /* device nodes show "major, minor" instead of a size */
            ksnprintf(dev, sizeof dev, "%u, %u", e[i].st.rdev >> 8, e[i].st.rdev & 0xff);
            sh_printf("%s %*u %u %u %*s %s ", ms, wl, e[i].st.nlink, e[i].st.uid, e[i].st.gid, ws,
                      dev, tm);
        } else {
            sh_printf("%s %*u %u %u %*lu %s ", ms, wl, e[i].st.nlink, e[i].st.uid, e[i].st.gid, ws,
                      e[i].st.size, tm);
        }
        color_on(e[i].st.mode);
        sh_puts(e[i].name);
        color_off(e[i].st.mode);
        if (VFS_S_ISLNK(e[i].st.mode) && link) {
            int k = vfs_readlink(e[i].path, link, VFS_PATH_MAX - 1);
            if (k >= 0) { link[k] = 0; sh_printf(" -> %s", link); }
        }
        sh_puts("\n");
    }
    kfree(link);
}

static void ls_short(struct ls_ent *e, int n, int one) {
    int cols, rows;
    console_get_size(&cols, &rows);
    if (cols <= 0) cols = 80;
    int w = 1;
    for (int i = 0; i < n; i++) { int l = (int)strlen(e[i].name); if (l > w) w = l; }
    w += 2;
    int per = (one || !sh_out_is_console()) ? 1 : cols / w;
    if (per < 1) per = 1;
    int nrows = (n + per - 1) / per;
    for (int r = 0; r < nrows; r++) {
        for (int c = 0; c < per; c++) {
            int i = c * nrows + r; /* column-major, like GNU ls */
            if (i >= n) break;
            int last = c == per - 1 || (c + 1) * nrows + r >= n;
            color_on(e[i].st.mode);
            sh_puts(e[i].name);
            color_off(e[i].st.mode);
            if (!last) sh_printf("%*s", w - (int)strlen(e[i].name), "");
        }
        sh_puts("\n");
    }
}

static void ls_free(struct ls_ent *e, int n) {
    for (int i = 0; i < n; i++) { kfree(e[i].name); kfree(e[i].path); }
    kfree(e);
}

static int ls_dir(const char *path, int all, int lng, int one) {
    struct namelist l;
    int r = list_dir(path, all ? 2 : 0, &l);
    if (r < 0) { sh_err("ls: cannot open directory '%s': %s\n", path, vfs_strerror(r)); return 1; }
    struct ls_ent *e = kzalloc((size_t)(l.n ? l.n : 1) * sizeof *e);
    if (!e) { names_free(&l); sh_err("ls: out of memory\n"); return 1; }
    int status = 0;
    for (int i = 0; i < l.n; i++) {
        e[i].name = l.v[i];
        l.v[i] = 0;
        e[i].path = path_alloc();
        if (!e[i].path || join(e[i].path, path, e[i].name) < 0) continue;
        int k = vfs_lstat(e[i].path, &e[i].st);
        if (k < 0) { sh_err("ls: cannot access '%s': %s\n", e[i].path, vfs_strerror(k)); status = 1; }
        else e[i].ok = 1;
    }
    int n = l.n;
    names_free(&l);
    if (lng) ls_long(e, n, 1);
    else ls_short(e, n, one);
    ls_free(e, n);
    return status;
}

static int cmd_ls(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "la1d", &o, "[-l] [-a] [-1] [-d] [PATH...]") < 0) return 2;
    if (!sh_fs_ready("ls")) return 1;
    static char dot[] = ".";
    if (!o.nops) { o.ops[0] = dot; o.nops = 1; }
    int lng = o.on['l'], all = o.on['a'], one = o.on['1'], dflag = o.on['d'], status = 0;
    struct ls_ent *files = kzalloc((size_t)o.nops * sizeof *files);
    char **dirs = kzalloc((size_t)o.nops * sizeof *dirs);
    if (!files || !dirs) { kfree(files); kfree(dirs); return 1; }
    int nf = 0, nd = 0;
    for (int i = 0; i < o.nops; i++) {
        struct vfs_stat st;
        /* Like GNU ls: operands that are symlinks to directories are listed as directories
         * unless -l or -d asks about the link itself. */
        int r = (lng || dflag) ? vfs_lstat(o.ops[i], &st) : vfs_stat(o.ops[i], &st);
        if (r == -VFS_ENOENT && !lng && !dflag) r = vfs_lstat(o.ops[i], &st); /* dangling link */
        if (r < 0) {
            sh_err("ls: cannot access '%s': %s\n", o.ops[i], vfs_strerror(r));
            status = 2;
            continue;
        }
        if (VFS_S_ISDIR(st.mode) && !dflag) { dirs[nd++] = o.ops[i]; continue; }
        size_t pl = strlen(o.ops[i]) + 1;
        files[nf].name = kmalloc(pl);
        files[nf].path = kmalloc(pl);
        if (!files[nf].name || !files[nf].path) continue;
        memcpy(files[nf].name, o.ops[i], pl);
        memcpy(files[nf].path, o.ops[i], pl);
        files[nf].st = st;
        files[nf].ok = 1;
        nf++;
    }
    for (int i = 1; i < nf; i++) /* sort operands by name */
        for (int j = i; j > 0 && strcmp(files[j - 1].name, files[j].name) > 0; j--) {
            struct ls_ent t = files[j]; files[j] = files[j - 1]; files[j - 1] = t;
        }
    sort_strings(dirs, nd);
    if (nf) { if (lng) ls_long(files, nf, 0); else ls_short(files, nf, one); }
    for (int i = 0; i < nd && !sh_interrupted(); i++) {
        if (nf || nd > 1 || status) sh_printf("%s%s:\n", (nf || i) ? "\n" : "", dirs[i]);
        if (ls_dir(dirs[i], all, lng, one)) status = 1;
    }
    ls_free(files, nf);
    kfree(dirs);
    return status;
}

/* ---- cd, pwd, touch, mkdir, rmdir ------------------------------------------------- */

static int cmd_cd(int argc, char **argv) {
    if (argc > 2) { sh_err("cd: too many arguments\n"); return 1; }
    if (!sh_fs_ready("cd")) return 1;
    const char *p = argc == 2 ? argv[1] : "/";
    int r = vfs_chdir(p);
    if (r < 0) { sh_perror("cd", p, r); return 1; }
    return 0;
}

static int cmd_pwd(int argc, char **argv) {
    (void)argv;
    if (argc > 1) { sh_err("pwd: too many arguments\n"); return 1; }
    if (!sh_fs_ready("pwd")) return 1;
    char *b = path_alloc();
    if (!b) return 1;
    int r = vfs_getcwd(b, VFS_PATH_MAX);
    if (r < 0) sh_perror("pwd", 0, r);
    else sh_printf("%s\n", b);
    kfree(b);
    return r < 0;
}

static int cmd_touch(int argc, char **argv) {
    if (argc < 2) { sh_err("touch: missing file operand\nusage: touch FILE...\n"); return 1; }
    if (!sh_fs_ready("touch")) return 1;
    int status = 0;
    for (int i = 1; i < argc; i++) {
        int fd = vfs_open(argv[i], VFS_O_WRONLY | VFS_O_CREAT, 0644);
        if (fd == -VFS_EISDIR) continue; /* touching a directory: nothing to create */
        if (fd < 0) { sh_err("touch: cannot touch '%s': %s\n", argv[i], vfs_strerror(fd)); status = 1; continue; }
        /* There is no utimes() in the library: truncating to the current size is a metadata
         * update that refreshes mtime/ctime without changing the contents. */
        struct vfs_stat st;
        if (vfs_fstat(fd, &st) == 0) vfs_ftruncate(fd, st.size);
        vfs_close(fd);
    }
    return status;
}

static int mkdir_p(const char *path) {
    char *b = path_alloc();
    if (!b) return -VFS_ENOMEM;
    strlcpy(b, path, VFS_PATH_MAX);
    size_t n = strlen(b);
    int r = 0;
    for (size_t i = 1; i <= n && r == 0; i++) {
        if (b[i] != '/' && b[i] != 0) continue;
        if (b[i - 1] == '/') continue;
        char c = b[i];
        b[i] = 0;
        r = vfs_mkdir(b, 0755);
        if (r == -VFS_EEXIST) {
            struct vfs_stat st;
            r = vfs_stat(b, &st);
            if (r == 0 && !VFS_S_ISDIR(st.mode)) r = -VFS_ENOTDIR;
        }
        b[i] = c;
    }
    kfree(b);
    return r;
}

static int cmd_mkdir(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "p", &o, "[-p] DIR...") < 0) return 2;
    if (!o.nops) { sh_err("mkdir: missing operand\nusage: mkdir [-p] DIR...\n"); return 1; }
    if (!sh_fs_ready("mkdir")) return 1;
    int status = 0;
    for (int i = 0; i < o.nops; i++) {
        int r = o.on['p'] ? mkdir_p(o.ops[i]) : vfs_mkdir(o.ops[i], 0755);
        if (r < 0) { sh_err("mkdir: cannot create directory '%s': %s\n", o.ops[i], vfs_strerror(r)); status = 1; }
    }
    return status;
}

static int cmd_rmdir(int argc, char **argv) {
    if (argc < 2) { sh_err("rmdir: missing operand\nusage: rmdir DIR...\n"); return 1; }
    if (!sh_fs_ready("rmdir")) return 1;
    int status = 0;
    for (int i = 1; i < argc; i++) {
        int r = vfs_rmdir(argv[i]);
        if (r < 0) {
            sh_err("rmdir: failed to remove '%s': %s%s\n", argv[i], vfs_strerror(r),
                   r == -VFS_EBUSY ? " (is it the current directory?)" : "");
            status = 1;
        }
    }
    return status;
}

/* ---- rm ---------------------------------------------------------------------------- */

static int rm_tree(const char *path, int force) {
    struct namelist l;
    int r = list_dir(path, 1, &l), status = 0;
    if (r < 0) { sh_err("rm: cannot read '%s': %s\n", path, vfs_strerror(r)); return 1; }
    char *child = path_alloc();
    if (!child) { names_free(&l); return 1; }
    for (int i = 0; i < l.n; i++) {
        if (interrupted_msg("rm")) { status = 1; break; }
        if (join(child, path, l.v[i]) < 0) { sh_perror("rm", l.v[i], -VFS_ENAMETOOLONG); status = 1; continue; }
        struct vfs_stat st;
        r = vfs_lstat(child, &st);
        if (r == 0 && VFS_S_ISDIR(st.mode)) { status |= rm_tree(child, force); continue; }
        if (r == 0) r = vfs_unlink(child);
        if (r < 0 && !(force && r == -VFS_ENOENT)) {
            sh_err("rm: cannot remove '%s': %s\n", child, vfs_strerror(r));
            status = 1;
        }
    }
    kfree(child);
    names_free(&l);
    if (sh_interrupted()) return 1;
    r = vfs_rmdir(path);
    if (r < 0 && !(force && r == -VFS_ENOENT)) {
        sh_err("rm: cannot remove '%s': %s%s\n", path, vfs_strerror(r),
               r == -VFS_EBUSY ? " (it is the current directory; cd out of it first)" : "");
        status = 1;
    }
    return status;
}

static int cmd_rm(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "rRf", &o, "[-r] [-f] FILE...") < 0) return 2;
    int rec = o.on['r'] || o.on['R'], force = o.on['f'], status = 0;
    if (!o.nops) {
        if (force) return 0;
        sh_err("rm: missing operand\nusage: rm [-r] [-f] FILE...\n");
        return 1;
    }
    if (!sh_fs_ready("rm")) return 1;
    char *b = path_alloc();
    if (!b) return 1;
    for (int i = 0; i < o.nops && !sh_interrupted(); i++) {
        const char *p = o.ops[i];
        base_name(p, b, VFS_PATH_MAX);
        if (!strcmp(b, ".") || !strcmp(b, "..")) {
            sh_err("rm: refusing to remove '.' or '..' directory: skipping '%s'\n", p);
            status = 1;
            continue;
        }
        if (!strcmp(b, "/")) {
            sh_err("rm: it is dangerous to operate recursively on '/'\n");
            status = 1;
            continue;
        }
        struct vfs_stat st;
        int r = vfs_lstat(p, &st);
        if (r < 0) {
            if (!(force && r == -VFS_ENOENT)) { sh_err("rm: cannot remove '%s': %s\n", p, vfs_strerror(r)); status = 1; }
            continue;
        }
        if (VFS_S_ISDIR(st.mode)) {
            if (!rec) { sh_err("rm: cannot remove '%s': Is a directory\n", p); status = 1; continue; }
            status |= rm_tree(p, force);
            continue;
        }
        r = vfs_unlink(p);
        if (r < 0) { sh_err("rm: cannot remove '%s': %s\n", p, vfs_strerror(r)); status = 1; }
    }
    kfree(b);
    return status;
}

/* ---- cp ---------------------------------------------------------------------------- */

static int copy_file(const char *src, const char *dst, uint32_t perm) {
    int in = vfs_open(src, VFS_O_RDONLY, 0);
    if (in < 0) { sh_err("cp: cannot open '%s' for reading: %s\n", src, vfs_strerror(in)); return 1; }
    int out = vfs_open(dst, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC, perm & 0777);
    if (out < 0) {
        sh_err("cp: cannot create regular file '%s': %s\n", dst, vfs_strerror(out));
        vfs_close(in);
        return 1;
    }
    char *buf = kmalloc(IO_CHUNK);
    int status = 0;
    if (!buf) { sh_err("cp: out of memory\n"); status = 1; }
    while (buf) {
        if (interrupted_msg("cp")) { status = 1; break; }
        int64_t n = vfs_read(in, buf, IO_CHUNK);
        if (n < 0) { sh_err("cp: error reading '%s': %s\n", src, vfs_strerror((int)n)); status = 1; break; }
        if (!n) break;
        int64_t w = vfs_write(out, buf, (size_t)n);
        if (w != n) {
            sh_err("cp: error writing '%s': %s\n", dst, vfs_strerror(w < 0 ? (int)w : -VFS_ENOSPC));
            status = 1;
            break;
        }
    }
    kfree(buf);
    vfs_close(in);
    vfs_close(out);
    return status;
}

static int copy_any(const char *src, const char *dst, int rec);

static int copy_tree(const char *src, const char *dst, uint32_t perm) {
    struct vfs_stat st;
    int r = vfs_mkdir(dst, perm & 0777);
    if (r == -VFS_EEXIST && vfs_stat(dst, &st) == 0 && VFS_S_ISDIR(st.mode)) r = 0;
    if (r < 0) { sh_err("cp: cannot create directory '%s': %s\n", dst, vfs_strerror(r)); return 1; }
    struct namelist l;
    if ((r = list_dir(src, 1, &l)) < 0) { sh_err("cp: cannot read '%s': %s\n", src, vfs_strerror(r)); return 1; }
    char *s = path_alloc(), *d = path_alloc();
    int status = 0;
    for (int i = 0; s && d && i < l.n; i++) {
        if (interrupted_msg("cp")) { status = 1; break; }
        if (join(s, src, l.v[i]) < 0 || join(d, dst, l.v[i]) < 0) {
            sh_perror("cp", l.v[i], -VFS_ENAMETOOLONG);
            status = 1;
            continue;
        }
        status |= copy_any(s, d, 1);
    }
    kfree(s); kfree(d);
    names_free(&l);
    return status;
}

/* Copy one operand. With -r symlinks are copied as symlinks (GNU cp -R default). */
static int copy_any(const char *src, const char *dst, int rec) {
    struct vfs_stat st, dt;
    int r = rec ? vfs_lstat(src, &st) : vfs_stat(src, &st);
    if (r < 0) { sh_err("cp: cannot stat '%s': %s\n", src, vfs_strerror(r)); return 1; }
    if (vfs_stat(dst, &dt) == 0 && dt.ino == st.ino && dt.dev == st.dev) {
        sh_err("cp: '%s' and '%s' are the same file\n", src, dst);
        return 1;
    }
    if (VFS_S_ISDIR(st.mode)) {
        if (!rec) { sh_err("cp: -r not specified; omitting directory '%s'\n", src); return 1; }
        char *parent = path_alloc();
        if (!parent) return 1;
        dir_name(dst, parent, VFS_PATH_MAX);
        int inside = vfs_is_ancestor(src, parent);
        kfree(parent);
        if (inside > 0) {
            sh_err("cp: cannot copy a directory, '%s', into itself, '%s'\n", src, dst);
            return 1;
        }
        return copy_tree(src, dst, st.mode);
    }
    if (VFS_S_ISLNK(st.mode)) {
        char *t = path_alloc();
        if (!t) return 1;
        int n = vfs_readlink(src, t, VFS_PATH_MAX - 1);
        if (n >= 0) {
            t[n] = 0;
            if (vfs_lstat(dst, &dt) == 0 && !VFS_S_ISDIR(dt.mode)) vfs_unlink(dst);
            n = vfs_symlink(t, dst);
        }
        kfree(t);
        if (n < 0) { sh_err("cp: cannot create symbolic link '%s': %s\n", dst, vfs_strerror(n)); return 1; }
        return 0;
    }
    return copy_file(src, dst, st.mode);
}

static int cmd_cp(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "rR", &o, "[-r] SOURCE... DEST") < 0) return 2;
    if (o.nops < 2) {
        sh_err("cp: %s\nusage: cp [-r] SOURCE... DEST\n", o.nops ? "missing destination file operand" : "missing file operand");
        return 1;
    }
    if (!sh_fs_ready("cp")) return 1;
    int rec = o.on['r'] || o.on['R'], status = 0;
    const char *dst = o.ops[o.nops - 1];
    struct vfs_stat st;
    int dst_dir = vfs_stat(dst, &st) == 0 && VFS_S_ISDIR(st.mode);
    if (o.nops > 2 && !dst_dir) { sh_err("cp: target '%s' is not a directory\n", dst); return 1; }
    char *b = path_alloc(), *t = path_alloc();
    for (int i = 0; b && t && i < o.nops - 1 && !sh_interrupted(); i++) {
        const char *target = dst;
        if (dst_dir) {
            base_name(o.ops[i], b, VFS_PATH_MAX);
            if (join(t, dst, b) < 0) { sh_perror("cp", dst, -VFS_ENAMETOOLONG); status = 1; continue; }
            target = t;
        }
        status |= copy_any(o.ops[i], target, rec);
    }
    kfree(b); kfree(t);
    return status;
}

/* ---- mv, ln ------------------------------------------------------------------------ */

static int cmd_mv(int argc, char **argv) {
    if (argc < 3) { sh_err("mv: missing %s operand\nusage: mv SOURCE... DEST\n", argc < 2 ? "file" : "destination file"); return 1; }
    if (!sh_fs_ready("mv")) return 1;
    const char *dst = argv[argc - 1];
    struct vfs_stat st;
    int dst_dir = vfs_stat(dst, &st) == 0 && VFS_S_ISDIR(st.mode), status = 0;
    if (argc > 3 && !dst_dir) { sh_err("mv: target '%s' is not a directory\n", dst); return 1; }
    char *b = path_alloc(), *t = path_alloc();
    for (int i = 1; b && t && i < argc - 1; i++) {
        const char *target = dst;
        if (dst_dir) {
            base_name(argv[i], b, VFS_PATH_MAX);
            if (join(t, dst, b) < 0) { sh_perror("mv", dst, -VFS_ENAMETOOLONG); status = 1; continue; }
            target = t;
        }
        int r = vfs_rename(argv[i], target);
        if (r == -VFS_EINVAL)
            sh_err("mv: cannot move '%s' to a subdirectory of itself, '%s'\n", argv[i], target);
        else if (r < 0)
            sh_err("mv: cannot move '%s' to '%s': %s\n", argv[i], target, vfs_strerror(r));
        if (r < 0) status = 1;
    }
    kfree(b); kfree(t);
    return status;
}

static int cmd_ln(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "sf", &o, "[-s] [-f] TARGET [LINK_NAME | DIR]") < 0) return 2;
    if (o.nops < 1 || o.nops > 2) { sh_err("usage: ln [-s] [-f] TARGET [LINK_NAME | DIR]\n"); return 1; }
    if (!sh_fs_ready("ln")) return 1;
    char *b = path_alloc(), *t = path_alloc();
    if (!b || !t) { kfree(b); kfree(t); return 1; }
    const char *target = o.ops[0], *link = o.nops == 2 ? o.ops[1] : 0;
    struct vfs_stat st;
    base_name(target, b, VFS_PATH_MAX);
    int r = 0;
    if (!link) link = b;
    else if (vfs_stat(link, &st) == 0 && VFS_S_ISDIR(st.mode)) {
        if ((r = join(t, link, b)) == 0) link = t;
    }
    if (r == 0 && o.on['f'] && vfs_lstat(link, &st) == 0 && !VFS_S_ISDIR(st.mode)) vfs_unlink(link);
    if (r == 0) r = o.on['s'] ? vfs_symlink(target, link) : vfs_link(target, link);
    if (r < 0) {
        if (r == -VFS_EPERM && !o.on['s']) sh_err("ln: '%s': hard link not allowed for directory\n", target);
        else sh_err("ln: failed to create %s link '%s': %s\n", o.on['s'] ? "symbolic" : "hard", link,
                    vfs_strerror(r));
    }
    kfree(b); kfree(t);
    return r < 0;
}

/* ---- stat, du ---------------------------------------------------------------------- */

static void octal4(uint32_t v, char *s) {
    for (int i = 3; i >= 0; i--) { s[i] = (char)('0' + (v & 7)); v >>= 3; }
    s[4] = 0;
}

static int cmd_stat(int argc, char **argv) {
    if (argc < 2) { sh_err("stat: missing operand\nusage: stat FILE...\n"); return 1; }
    if (!sh_fs_ready("stat")) return 1;
    int status = 0;
    char *link = path_alloc();
    for (int i = 1; i < argc && link; i++) {
        struct vfs_stat st;
        int r = vfs_lstat(argv[i], &st);
        if (r < 0) { sh_err("stat: cannot stat '%s': %s\n", argv[i], vfs_strerror(r)); status = 1; continue; }
        char ms[11], oc[5], tm[48];
        mode_string(st.mode, ms);
        octal4(st.mode & 07777, oc);
        sh_printf("  File: %s", argv[i]);
        if (VFS_S_ISLNK(st.mode)) {
            int k = vfs_readlink(argv[i], link, VFS_PATH_MAX - 1);
            if (k >= 0) { link[k] = 0; sh_printf(" -> %s", link); }
        }
        sh_printf("\n  Size: %-10lu Blocks: %-8lu IO Block: %-6u %s\n", st.size,
                  st.blocks * st.blksize / 512, st.blksize, type_name(st.mode));
        sh_printf("Device: %-9u Inode: %-9lu Links: %u\n", st.dev, st.ino, st.nlink);
        sh_printf("Access: (%s/%s)  Uid: %u  Gid: %u\n", oc, ms, st.uid, st.gid);
        sh_fmt_time(st.atime_ns, tm, sizeof tm, 1); sh_printf("Access: %s\n", tm);
        sh_fmt_time(st.mtime_ns, tm, sizeof tm, 1); sh_printf("Modify: %s\n", tm);
        sh_fmt_time(st.ctime_ns, tm, sizeof tm, 1); sh_printf("Change: %s\n", tm);
        sh_fmt_time(st.crtime_ns, tm, sizeof tm, 1); sh_printf(" Birth: %s\n", tm);
    }
    kfree(link);
    return status;
}

static void print_size(uint64_t bytes, int human) {
    char b[24];
    if (human) sh_fmt_human(bytes, b, sizeof b);
    else ksnprintf(b, sizeof b, "%lu", (bytes + 1023) / 1024);
    sh_printf("%s", b);
}

/* Returns bytes allocated under path; prints directories unless summary. */
static uint64_t du_walk(const char *path, int summary, int human, int *status) {
    struct vfs_stat st;
    int r = vfs_lstat(path, &st);
    if (r < 0) { sh_err("du: cannot access '%s': %s\n", path, vfs_strerror(r)); *status = 1; return 0; }
    uint64_t total = st.blocks * st.blksize;
    if (!VFS_S_ISDIR(st.mode)) return total;
    struct namelist l;
    if ((r = list_dir(path, 1, &l)) < 0) {
        sh_err("du: cannot read directory '%s': %s\n", path, vfs_strerror(r));
        *status = 1;
        return total;
    }
    char *child = path_alloc();
    for (int i = 0; child && i < l.n; i++) {
        if (sh_interrupted()) break;
        if (join(child, path, l.v[i]) < 0) continue;
        total += du_walk(child, summary, human, status);
    }
    kfree(child);
    names_free(&l);
    if (!summary && !sh_interrupted()) { print_size(total, human); sh_printf("\t%s\n", path); }
    return total;
}

static int cmd_du(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "sh", &o, "[-s] [-h] [PATH...]") < 0) return 2;
    if (!sh_fs_ready("du")) return 1;
    static char dot[] = ".";
    if (!o.nops) { o.ops[0] = dot; o.nops = 1; }
    int status = 0;
    for (int i = 0; i < o.nops && !sh_interrupted(); i++) {
        struct vfs_stat st;
        uint64_t t = du_walk(o.ops[i], o.on['s'], o.on['h'], &status);
        int isdir = vfs_lstat(o.ops[i], &st) == 0 && VFS_S_ISDIR(st.mode);
        if ((o.on['s'] || !isdir) && !sh_interrupted() && vfs_lstat(o.ops[i], &st) == 0) {
            print_size(t, o.on['h']);
            sh_printf("\t%s\n", o.ops[i]);
        }
    }
    if (interrupted_msg("du")) status = 1;
    return status;
}

/* ---- cat, more, head, tail, wc ------------------------------------------------------ */

static int open_for_read(const char *cmd, const char *path) {
    int fd = vfs_open(path, VFS_O_RDONLY, 0);
    if (fd < 0) { sh_perror(cmd, path, fd); return fd; }
    struct vfs_stat st;
    if (vfs_fstat(fd, &st) == 0 && VFS_S_ISDIR(st.mode)) {
        sh_perror(cmd, path, -VFS_EISDIR);
        vfs_close(fd);
        return -VFS_EISDIR;
    }
    return fd;
}

static int cat_files(const char *cmd, int argc, char **argv) {
    if (argc < 2) { sh_err("%s: missing file operand (there is no standard input yet)\nusage: %s FILE...\n", cmd, cmd); return 1; }
    if (!sh_fs_ready(cmd)) return 1;
    char *buf = kmalloc(IO_CHUNK);
    if (!buf) return 1;
    int status = 0;
    for (int i = 1; i < argc && !sh_interrupted(); i++) {
        int fd = open_for_read(cmd, argv[i]);
        if (fd < 0) { status = 1; continue; }
        for (;;) {
            if (interrupted_msg(cmd)) { status = 1; break; }
            /* Console output is slow; smaller chunks keep Ctrl+C responsive. */
            int64_t n = vfs_read(fd, buf, sh_out_is_console() ? 4096 : IO_CHUNK);
            if (n < 0) { sh_perror(cmd, argv[i], (int)n); status = 1; break; }
            if (!n) break;
            sh_write(buf, (size_t)n);
        }
        vfs_close(fd);
    }
    kfree(buf);
    return status;
}

static int cmd_cat(int argc, char **argv) { return cat_files("cat", argc, argv); }

static int cmd_more(int argc, char **argv) {
    sh_pager_begin();
    int r = cat_files("more", argc, argv);
    sh_pager_end();
    return r;
}

static int parse_count(const char *cmd, const char *s, uint64_t *n) {
    if (!s) { *n = 10; return 0; }
    if (sh_parse_u64(s, n)) { sh_err("%s: invalid number of lines: '%s'\n", cmd, s); return -1; }
    return 0;
}

static int head_one(int fd, uint64_t lines, char *buf) {
    uint64_t seen = 0;
    while (seen < lines) {
        if (interrupted_msg("head")) return 1;
        int64_t n = vfs_read(fd, buf, 4096);
        if (n < 0) return (int)n;
        if (!n) break;
        size_t k = 0;
        while (k < (size_t)n && seen < lines) if (buf[k++] == '\n') seen++;
        sh_write(buf, k);
    }
    return 0;
}

static int tail_one(int fd, uint64_t lines, char *buf) {
    struct vfs_stat st;
    int r = vfs_fstat(fd, &st);
    if (r < 0) return r;
    uint64_t pos = st.size, start = 0, seen = 0;
    int skip_last = 1; /* a final newline ends the last line rather than starting another */
    while (pos > 0 && lines) {
        uint64_t n = pos < 4096 ? pos : 4096;
        pos -= n;
        int64_t got = vfs_pread(fd, buf, n, pos);
        if (got < 0) return (int)got;
        int found = 0;
        for (int64_t i = got - 1; i >= 0; i--) {
            if (buf[i] != '\n') { skip_last = 0; continue; }
            if (skip_last) { skip_last = 0; continue; }
            if (++seen == lines) { start = pos + (uint64_t)i + 1; found = 1; break; }
        }
        if (found) break;
        if (interrupted_msg("tail")) return 1;
    }
    if (!lines) start = st.size;
    vfs_lseek(fd, (int64_t)start, VFS_SEEK_SET);
    for (;;) {
        if (interrupted_msg("tail")) return 1;
        int64_t n = vfs_read(fd, buf, 4096);
        if (n < 0) return (int)n;
        if (!n) break;
        sh_write(buf, (size_t)n);
    }
    return 0;
}

static int head_tail(int argc, char **argv, int tail) {
    const char *cmd = tail ? "tail" : "head";
    struct sh_opts o;
    if (sh_getopts(argc, argv, "n:", &o, "[-n N] FILE...") < 0) return 2;
    uint64_t lines;
    if (parse_count(cmd, o.val['n'], &lines) < 0) return 1;
    if (!o.nops) { sh_err("%s: missing file operand\nusage: %s [-n N] FILE...\n", cmd, cmd); return 1; }
    if (!sh_fs_ready(cmd)) return 1;
    char *buf = kmalloc(4096);
    if (!buf) return 1;
    int status = 0;
    for (int i = 0; i < o.nops && !sh_interrupted(); i++) {
        int fd = open_for_read(cmd, o.ops[i]);
        if (fd < 0) { status = 1; continue; }
        if (o.nops > 1) sh_printf("%s==> %s <==\n", i ? "\n" : "", o.ops[i]);
        int r = tail ? tail_one(fd, lines, buf) : head_one(fd, lines, buf);
        if (r < 0) { sh_perror(cmd, o.ops[i], r); status = 1; }
        else if (r > 0) status = 1;
        vfs_close(fd);
    }
    kfree(buf);
    return status;
}

static int cmd_head(int argc, char **argv) { return head_tail(argc, argv, 0); }
static int cmd_tail(int argc, char **argv) { return head_tail(argc, argv, 1); }

static int cmd_wc(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "lwc", &o, "[-l] [-w] [-c] FILE...") < 0) return 2;
    if (!o.nops) { sh_err("wc: missing file operand\nusage: wc [-l] [-w] [-c] FILE...\n"); return 1; }
    if (!sh_fs_ready("wc")) return 1;
    int all = !o.on['l'] && !o.on['w'] && !o.on['c'], status = 0;
    uint64_t tl = 0, tw = 0, tc = 0;
    char *buf = kmalloc(IO_CHUNK);
    if (!buf) return 1;
    for (int i = 0; i < o.nops && !sh_interrupted(); i++) {
        int fd = open_for_read("wc", o.ops[i]);
        if (fd < 0) { status = 1; continue; }
        uint64_t l = 0, w = 0, c = 0;
        int inword = 0, bad = 0;
        for (;;) {
            if (interrupted_msg("wc")) { bad = 1; break; }
            int64_t n = vfs_read(fd, buf, IO_CHUNK);
            if (n < 0) { sh_perror("wc", o.ops[i], (int)n); bad = 1; break; }
            if (!n) break;
            c += (uint64_t)n;
            for (int64_t k = 0; k < n; k++) {
                char ch = buf[k];
                if (ch == '\n') l++;
                int sp = ch == ' ' || ch == '\n' || ch == '\t' || ch == '\r' || ch == '\v' || ch == '\f';
                if (!sp && !inword) w++;
                inword = !sp;
            }
        }
        vfs_close(fd);
        if (bad) { status = 1; continue; }
        if (all || o.on['l']) sh_printf("%7lu ", l);
        if (all || o.on['w']) sh_printf("%7lu ", w);
        if (all || o.on['c']) sh_printf("%7lu ", c);
        sh_printf("%s\n", o.ops[i]);
        tl += l; tw += w; tc += c;
    }
    if (o.nops > 1) {
        if (all || o.on['l']) sh_printf("%7lu ", tl);
        if (all || o.on['w']) sh_printf("%7lu ", tw);
        if (all || o.on['c']) sh_printf("%7lu ", tc);
        sh_puts("total\n");
    }
    kfree(buf);
    return status;
}

/* ---- hexdump ----------------------------------------------------------------------- */

static void hex_line(uint64_t off, const uint8_t *b, int n) {
    static const char hx[] = "0123456789abcdef";
    char line[80];
    int p = ksnprintf(line, sizeof line, "%08lx  ", off);
    for (int i = 0; i < 16; i++) {
        if (i < n) { line[p++] = hx[b[i] >> 4]; line[p++] = hx[b[i] & 15]; line[p++] = ' '; }
        else { line[p++] = ' '; line[p++] = ' '; line[p++] = ' '; }
        if (i == 7) line[p++] = ' ';
    }
    line[p++] = ' ';
    line[p++] = '|';
    for (int i = 0; i < n; i++) line[p++] = (b[i] >= 0x20 && b[i] < 0x7f) ? (char)b[i] : '.';
    line[p++] = '|';
    line[p++] = '\n';
    sh_write(line, (size_t)p);
}

static int cmd_hexdump(int argc, char **argv) {
    struct sh_opts o;
    const char *usage = "[-C] [-s OFFSET] [-n LENGTH] FILE";
    if (sh_getopts(argc, argv, "Cs:n:", &o, usage) < 0) return 2;
    if (o.nops != 1) { sh_err("usage: hexdump %s\n", usage); return 1; }
    uint64_t skip = 0, len = UINT64_MAX;
    if (o.val['s'] && sh_parse_u64(o.val['s'], &skip)) { sh_err("hexdump: bad offset '%s'\n", o.val['s']); return 1; }
    if (o.val['n'] && sh_parse_u64(o.val['n'], &len)) { sh_err("hexdump: bad length '%s'\n", o.val['n']); return 1; }
    if (!sh_fs_ready("hexdump")) return 1;
    int fd = open_for_read("hexdump", o.ops[0]);
    if (fd < 0) return 1;
    uint8_t *buf = kmalloc(4096);
    uint8_t prev[16];
    int have_prev = 0, starred = 0, status = 0;
    uint64_t off = skip, left = len;
    sh_pager_begin();
    while (buf && left) {
        if (interrupted_msg("hexdump")) { status = 1; break; }
        size_t want = left < 4096 ? (size_t)left : 4096;
        int64_t n = vfs_pread(fd, buf, want, off);
        if (n < 0) { sh_perror("hexdump", o.ops[0], (int)n); status = 1; break; }
        if (!n) break;
        for (int64_t i = 0; i < n; i += 16) {
            int k = n - i < 16 ? (int)(n - i) : 16;
            if (k == 16 && have_prev && !memcmp(prev, buf + i, 16)) {
                if (!starred) sh_puts("*\n");
                starred = 1;
            } else {
                hex_line(off + (uint64_t)i, buf + i, k);
                starred = 0;
            }
            if (k == 16) { memcpy(prev, buf + i, 16); have_prev = 1; }
        }
        off += (uint64_t)n;
        left -= (uint64_t)n;
    }
    if (!status && off > skip) sh_printf("%08lx\n", off);
    sh_pager_end();
    kfree(buf);
    vfs_close(fd);
    return status;
}

/* ---- write ------------------------------------------------------------------------- */

static int cmd_write(int argc, char **argv) {
    int i = 1, append = 0;
    if (argc > 1 && !strcmp(argv[1], "-a")) { append = 1; i++; }
    if (argc - i < 1) { sh_err("usage: write [-a] FILE [TEXT...]   (\\n and \\t in TEXT are expanded)\n"); return 1; }
    if (!sh_fs_ready("write")) return 1;
    const char *path = argv[i++];
    size_t cap = SH_LINE_MAX * 2, n = 0;
    char *text = kmalloc(cap);
    if (!text) return 1;
    for (int first = i; i < argc; i++) {
        if (i > first && n < cap - 2) text[n++] = ' ';
        for (const char *s = argv[i]; *s && n < cap - 2; s++) {
            if (s[0] == '\\' && s[1] == 'n') { text[n++] = '\n'; s++; }
            else if (s[0] == '\\' && s[1] == 't') { text[n++] = '\t'; s++; }
            else text[n++] = *s;
        }
    }
    text[n++] = '\n';
    int fd = vfs_open(path, VFS_O_WRONLY | VFS_O_CREAT | (append ? VFS_O_APPEND : VFS_O_TRUNC), 0644);
    int status = 0;
    if (fd < 0) { sh_perror("write", path, fd); status = 1; }
    else {
        int64_t w = vfs_write(fd, text, n);
        if (w != (int64_t)n) { sh_perror("write", path, w < 0 ? (int)w : -VFS_ENOSPC); status = 1; }
        vfs_close(fd);
    }
    kfree(text);
    return status;
}

/* ---- disks: df, sync, mount, umount, lsblk, mkfs, mkram --------------------------- */

static int cmd_df(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "hki", &o, "[-h] [-k] [-i]") < 0) return 2;
    if (!sh_fs_ready("df")) return 1;
    int human = !o.on['k'];
    if (o.on['i']) sh_printf("%-12s %10s %10s %10s %5s %s\n", "Filesystem", "Inodes", "IUsed", "IFree", "IUse%", "Mounted on");
    else sh_printf("%-12s %-8s %9s %9s %9s %5s %s\n", "Filesystem", "Type", human ? "Size" : "1K-blocks",
                   "Used", "Avail", "Use%", "Mounted on");
    for (int i = 0;; i++) {
        const struct vfs_mount *m = vfs_get_mount(i);
        if (!m) break;
        struct vfs_statfs s;
        int r = vfs_statfs(m->path, &s);
        if (r < 0) { sh_perror("df", m->path, r); continue; }
        if (o.on['i']) {
            uint64_t used = s.total_inodes - s.free_inodes;
            sh_printf("%-12s %10lu %10lu %10lu %4lu%% %s\n", s.device, s.total_inodes, used, s.free_inodes,
                      s.total_inodes ? (used * 100 + s.total_inodes - 1) / s.total_inodes : 0, m->path);
            continue;
        }
        uint64_t total = s.total_blocks * s.block_size, avail = s.free_blocks * s.block_size;
        uint64_t used = total - avail;
        char a[16], b[16], c[16];
        if (human) { sh_fmt_human(total, a, sizeof a); sh_fmt_human(used, b, sizeof b); sh_fmt_human(avail, c, sizeof c); }
        else { ksnprintf(a, 16, "%lu", total / 1024); ksnprintf(b, 16, "%lu", used / 1024); ksnprintf(c, 16, "%lu", avail / 1024); }
        sh_printf("%-12s %-8s %9s %9s %9s %4lu%% %s\n", s.device, s.fstype, a, b, c,
                  total ? (used * 100 + total - 1) / total : 0, m->path);
    }
    return 0;
}

static int cmd_sync(int argc, char **argv) {
    (void)argc; (void)argv;
    if (!sh_fs_ready("sync")) return 1;
    int r = vfs_sync();
    if (r < 0) { sh_perror("sync", 0, r); return 1; }
    return 0;
}

static int cmd_mount(int argc, char **argv) {
    struct sh_opts o;
    if (sh_getopts(argc, argv, "r", &o, "[-r] [DEVICE]") < 0) return 2;
    if (o.nops > 1) { sh_err("usage: mount [-r] [DEVICE]   (mounts at /)\n"); return 1; }
    if (!o.nops) {
        int any = 0;
        for (int i = 0;; i++) {
            const struct vfs_mount *m = vfs_get_mount(i);
            if (!m) break;
            struct vfs_statfs s;
            any = 1;
            if (vfs_statfs(m->path, &s) < 0) { sh_printf("%s on %s\n", m->dev ? m->dev->name : "?", m->path); continue; }
            sh_printf("%s on %s type %s (%s, label '%s', journal %u blocks, %lu transaction%s replayed at mount)\n",
                      s.device, m->path, s.fstype, s.read_only ? "ro" : "rw", s.label, s.journal_blocks,
                      s.journal_replayed, s.journal_replayed == 1 ? "" : "s");
        }
        if (!any) sh_printf("nothing mounted (try 'lsblk', then 'mount DEVICE')\n");
        return 0;
    }
    const char *dev = o.ops[0];
    int r = vfs_mount(dev, "/", o.on['r'] ? VFS_MOUNT_RDONLY : 0);
    if (r == -VFS_EBUSY) sh_err("mount: / is already mounted, or %s is in use (umount first)\n", dev);
    else if (r == -VFS_ENXIO) sh_err("mount: %s: no such block device (see 'lsblk')\n", dev);
    else if (r == -VFS_EINVAL) sh_err("mount: %s: not a K36FS volume (use 'mkfs %s' to create one)\n", dev, dev);
    else if (r < 0) sh_err("mount: %s: %s\n", dev, vfs_strerror(r));
    return r < 0;
}

static int cmd_umount(int argc, char **argv) {
    if (argc > 2) { sh_err("usage: umount [/ | DEVICE]\n"); return 1; }
    if (!vfs_root_mounted()) { sh_err("umount: nothing is mounted\n"); return 1; }
    const struct vfs_mount *m = vfs_get_mount(0);
    if (argc == 2 && strcmp(argv[1], "/") && (!m->dev || strcmp(argv[1], m->dev->name))) {
        sh_err("umount: %s: not mounted\n", argv[1]);
        return 1;
    }
    int r = vfs_umount("/");
    if (r == -VFS_EBUSY) sh_err("umount: /: target is busy (files are open)\n");
    else if (r < 0) sh_err("umount: /: %s\n", vfs_strerror(r));
    return r < 0;
}

static void lsblk_row(struct block_device *d, int child) {
    char size[16];
    sh_fmt_human(d->sector_count * d->sector_size, size, sizeof size);
    const struct vfs_mount *m = vfs_mount_of_device(d);
    const char *mnt = m && m->dev == d ? m->path : "";
    sh_printf("%s%-*s %7s %6u %-4s %-11s %-5s %s%s\n", child ? "`-" : "", child ? 10 : 12, d->name, size,
              d->sector_size, child ? "part" : "disk", vfs_probe_type(d), mnt, d->model,
              d->read_only ? " (read-only)" : "");
}

static int cmd_lsblk(int argc, char **argv) {
    (void)argv;
    if (argc > 1) { sh_err("usage: lsblk\n"); return 1; }
    int n = block_device_count();
    if (!n) { sh_printf("no block devices (no AHCI/NVMe disk found; 'mkram' makes a RAM disk)\n"); return 0; }
    sh_printf("%-12s %7s %6s %-4s %-11s %-5s %s\n", "NAME", "SIZE", "SECTOR", "TYPE", "FSTYPE", "MOUNT", "MODEL");
    for (int i = 0; i < n; i++) {
        struct block_device *d = block_get(i);
        if (!d || d->parent) continue;
        lsblk_row(d, 0);
        for (int j = 0; j < n; j++) {
            struct block_device *p = block_get(j);
            if (p && p->parent == d) lsblk_row(p, 1);
        }
    }
    return 0;
}

static int is_boot_disk(struct block_device *d) {
    const char *t = vfs_probe_type(d);
    if (!strcmp(t, "fat") || !strcmp(t, "efi-system")) return 1;
    int n = block_device_count();
    for (int j = 0; j < n; j++) {
        struct block_device *p = block_get(j);
        if (p && p->parent == d) {
            t = vfs_probe_type(p);
            if (!strcmp(t, "fat") || !strcmp(t, "efi-system")) return 1;
        }
    }
    return 0;
}

static int cmd_mkfs(int argc, char **argv) {
    struct sh_opts o;
    const char *usage = "[-L LABEL] DEVICE";
    if (sh_getopts(argc, argv, "L:", &o, usage) < 0) return 2;
    if (o.nops != 1) { sh_err("usage: mkfs %s\n", usage); return 1; }
    struct block_device *d = block_find(o.ops[0]);
    if (!d) { sh_err("mkfs: %s: no such block device (see 'lsblk')\n", o.ops[0]); return 1; }
    if (vfs_mount_of_device(d)) { sh_err("mkfs: %s is mounted (or holds the mounted volume); umount it first\n", d->name); return 1; }
    if (d->read_only) { sh_err("mkfs: %s is read-only\n", d->name); return 1; }
    if (is_boot_disk(d)) { sh_err("mkfs: %s looks like the boot disk (FAT / EFI system partition); refusing\n", d->name); return 1; }
    const char *label = o.val['L'] ? o.val['L'] : "kern36";
    if (strlen(label) > 31) { sh_err("mkfs: label too long (max 31 characters)\n"); return 1; }
    char size[16];
    sh_fmt_human(d->sector_count * d->sector_size, size, sizeof size);
    const char *t = vfs_probe_type(d);
    sh_err("mkfs: this ERASES everything on %s (%s%s%s%s%s).\n", d->name, size, *d->model ? ", " : "", d->model,
           *t ? ", currently " : "", t);
    char answer[16];
    int n = sh_read_line("Type 'yes' to continue: ", answer, sizeof answer - 1);
    if (n < 0 || strcmp(answer, "yes")) { sh_err("mkfs: cancelled\n"); return 1; }
    int r = vfs_mkfs(d, label);
    if (r < 0) { sh_err("mkfs: %s: %s\n", d->name, vfs_strerror(r)); return 1; }
    sh_printf("mkfs: %s formatted as K36FS (label '%s'). Mount it with 'mount %s'.\n", d->name, label, d->name);
    return 0;
}

static int cmd_mkram(int argc, char **argv) {
    uint64_t mib;
    if (argc != 2 || sh_parse_u64(argv[1], &mib) || mib < 1 || mib > 1024) {
        sh_err("usage: mkram MIB   (1-1024; creates a RAM disk ramN for testing)\n");
        return 1;
    }
    struct block_device *d = ramdisk_create(mib << 20);
    if (!d) { sh_err("mkram: could not allocate %lu MiB\n", mib); return 1; }
    sh_printf("created %s (%lu MiB). Format it with 'mkfs %s'.\n", d->name, mib, d->name);
    return 0;
}

/* ---- tables ------------------------------------------------------------------------ */

const struct command sh_file_cmds[] = {
    { "ls",    "[-l] [-a] [-1] [-d] [PATH...]", "list directory contents", cmd_ls,
      "  -l long format (type/permissions, links, uid, gid, size, mtime, name -> target)\n"
      "  -a include dot files, -1 one name per line, -d list directories themselves" },
    { "cd",    "[DIR]",           "change directory (default /)", cmd_cd, 0 },
    { "pwd",   "",                "print the current directory", cmd_pwd, 0 },
    { "touch", "FILE...",         "create files / update their times", cmd_touch, 0 },
    { "mkdir", "[-p] DIR...",     "create directories (-p: with parents, no error if present)", cmd_mkdir, 0 },
    { "rmdir", "DIR...",          "remove empty directories", cmd_rmdir, 0 },
    { "rm",    "[-r] [-f] PATH...", "remove files (-r: directories too, -f: ignore missing)", cmd_rm, 0 },
    { "cp",    "[-r] SRC... DEST", "copy files (-r: directories)", cmd_cp, 0 },
    { "mv",    "SRC... DEST",     "move / rename", cmd_mv, 0 },
    { "ln",    "[-s] [-f] TARGET [LINK]", "make a hard link (-s: symbolic link)", cmd_ln, 0 },
    { "stat",  "PATH...",         "show file metadata", cmd_stat, 0 },
    { "du",    "[-s] [-h] [PATH...]", "disk usage in KiB (-s: totals only, -h: human)", cmd_du, 0 },
    { 0, 0, 0, 0, 0 },
};

const struct command sh_text_cmds[] = {
    { "cat",   "FILE...",         "print files", cmd_cat, 0 },
    { "more",  "FILE...",         "print files a screen at a time", cmd_more, 0 },
    { "head",  "[-n N] FILE...",  "first N lines (default 10)", cmd_head, 0 },
    { "tail",  "[-n N] FILE...",  "last N lines (default 10)", cmd_tail, 0 },
    { "wc",    "[-l] [-w] [-c] FILE...", "count lines, words and bytes", cmd_wc, 0 },
    { "hexdump", "[-s OFF] [-n LEN] FILE", "hex + ASCII dump (paged)", cmd_hexdump, 0 },
    { "write", "[-a] FILE TEXT...", "write TEXT and a newline to FILE (-a: append)", cmd_write, 0 },
    { "edit",  "FILE",            "line editor (type h inside for help)", cmd_edit,
      "  Commands: p [N [M]] print, a append, i N insert before N, d N [M] delete,\n"
      "  r N replace, w save, q quit (q! discards changes), wq save and quit, h help.\n"
      "  In a, i and r, enter text lines; a line with a single '.' ends input." },
    { 0, 0, 0, 0, 0 },
};

const struct command sh_disk_cmds[] = {
    { "lsblk", "",                "list block devices, partitions, filesystems", cmd_lsblk, 0 },
    { "df",    "[-h] [-k] [-i]",  "filesystem space (-k: KiB, -i: inodes)", cmd_df, 0 },
    { "mount", "[-r] [DEVICE]",   "list mounts, or mount DEVICE at /", cmd_mount, 0 },
    { "umount", "[/ | DEVICE]",   "unmount the root filesystem", cmd_umount, 0 },
    { "sync",  "",                "write all cached changes to disk", cmd_sync, 0 },
    { "mkfs",  "[-L LABEL] DEVICE", "create a K36FS filesystem (erases DEVICE)", cmd_mkfs,
      "  Asks you to type 'yes'. Refuses mounted devices and the FAT boot disk.\n"
      "  Typical first use: lsblk; mkfs ahci1; mount ahci1. 'mkram 16' makes a scratch RAM disk." },
    { "mkram", "MIB",             "create a RAM disk (for testing mkfs/mount)", cmd_mkram, 0 },
    { 0, 0, 0, 0, 0 },
};
