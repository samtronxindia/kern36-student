/* `edit FILE`: a small ed-like line editor for the kernel shell. No full-screen mode: the
 * file is a list of lines in memory, commands work on line numbers, and the result is
 * written back with one open(O_TRUNC) + write per line on 'w'. Limits are bounded so that
 * no input can exhaust the heap: EDIT_MAX_LINES lines, EDIT_MAX_BYTES bytes. */
#include <kernel/shell_internal.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/vfs.h>

#define EDIT_MAX_LINES 8192
#define EDIT_MAX_BYTES (1024u * 1024)

struct buffer {
    char **line;
    int n, cap;
    size_t bytes;
    int dirty;
    int no_final_newline;
};

static void buf_free(struct buffer *b) {
    for (int i = 0; i < b->n; i++) kfree(b->line[i]);
    kfree(b->line);
    memset(b, 0, sizeof *b);
}

/* Insert a copy of s (len bytes) before index at. */
static int buf_insert(struct buffer *b, int at, const char *s, size_t len) {
    if (b->n >= EDIT_MAX_LINES || b->bytes + len + 1 > EDIT_MAX_BYTES) return -VFS_EFBIG;
    if (b->n == b->cap) {
        int nc = b->cap ? b->cap * 2 : 64;
        char **nl = kmalloc((size_t)nc * sizeof *nl);
        if (!nl) return -VFS_ENOMEM;
        if (b->n) memcpy(nl, b->line, (size_t)b->n * sizeof *nl);
        kfree(b->line);
        b->line = nl;
        b->cap = nc;
    }
    char *c = kmalloc(len + 1);
    if (!c) return -VFS_ENOMEM;
    memcpy(c, s, len);
    c[len] = 0;
    memmove(b->line + at + 1, b->line + at, (size_t)(b->n - at) * sizeof *b->line);
    b->line[at] = c;
    b->n++;
    b->bytes += len + 1;
    return 0;
}

static void buf_delete(struct buffer *b, int at) {
    b->bytes -= strlen(b->line[at]) + 1;
    kfree(b->line[at]);
    memmove(b->line + at, b->line + at + 1, (size_t)(b->n - at - 1) * sizeof *b->line);
    b->n--;
}

static int load(struct buffer *b, const char *path) {
    struct vfs_stat st;
    int r = vfs_stat(path, &st);
    if (r == -VFS_ENOENT) return 1; /* new file */
    if (r < 0) return r;
    if (VFS_S_ISDIR(st.mode)) return -VFS_EISDIR;
    if (st.size > EDIT_MAX_BYTES) return -VFS_EFBIG;
    int fd = vfs_open(path, VFS_O_RDONLY, 0);
    if (fd < 0) return fd;
    char *text = kmalloc(st.size + 1);
    if (!text) { vfs_close(fd); return -VFS_ENOMEM; }
    int64_t got = 0;
    while ((uint64_t)got < st.size) {
        int64_t k = vfs_read(fd, text + got, st.size - (uint64_t)got);
        if (k < 0) { vfs_close(fd); kfree(text); return (int)k; }
        if (!k) break;
        got += k;
    }
    vfs_close(fd);
    r = 0;
    int64_t s = 0;
    for (int64_t i = 0; i <= got && r == 0; i++) {
        if (i == got && s == got) break; /* nothing after the final newline */
        if (i == got || text[i] == '\n') {
            r = buf_insert(b, b->n, text + s, (size_t)(i - s));
            s = i + 1;
        }
    }
    b->no_final_newline = got > 0 && text[got - 1] != '\n';
    kfree(text);
    return r;
}

static int save(struct buffer *b, const char *path) {
    int fd = vfs_open(path, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC, 0644);
    if (fd < 0) return fd;
    int r = 0;
    for (int i = 0; i < b->n && r == 0; i++) {
        size_t l = strlen(b->line[i]);
        int64_t w = l ? vfs_write(fd, b->line[i], l) : 0;
        if (w == (int64_t)l) w = vfs_write(fd, "\n", 1) == 1 ? 0 : -VFS_ENOSPC;
        else w = w < 0 ? w : -VFS_ENOSPC;
        r = (int)w;
    }
    vfs_close(fd);
    if (r == 0) { b->dirty = 0; b->no_final_newline = 0; }
    return r;
}

static void edit_help(void) {
    sh_puts("edit commands (N, M are line numbers; '$' is the last line):\n"
            "  p [N [M]]  print lines with numbers (all by default; also 'l')\n"
            "  a          append lines at the end      } type the text lines, then a line\n"
            "  i N        insert lines before line N   } containing only '.' to finish\n"
            "  r N        replace line N (type the new text)\n"
            "  d N [M]    delete line N (or lines N..M)\n"
            "  w          save            q  quit (q! discards unsaved changes)\n"
            "  wq         save and quit   h  this help\n");
}

/* Parse a line number (1-based; '$' = last). Returns -1 if invalid. */
static int line_no(const char *s, const struct buffer *b) {
    if (!s) return -1;
    if (!strcmp(s, "$")) return b->n;
    uint64_t v;
    if (sh_parse_u64(s, &v) || v > (uint64_t)EDIT_MAX_LINES + 1) return -1;
    return (int)v;
}

/* Read text lines until "." and insert them starting at index at. Returns lines added. */
static int input_lines(struct buffer *b, int at, char *in) {
    int added = 0;
    for (;;) {
        char prompt[24];
        ksnprintf(prompt, sizeof prompt, "%5d* ", at + added + 1);
        int n = sh_read_line(prompt, in, SH_LINE_MAX - 1);
        if (n < 0) { sh_puts("(input ended by Ctrl+C)\n"); break; }
        if (!strcmp(in, ".")) break;
        int r = buf_insert(b, at + added, in, (size_t)n);
        if (r < 0) { sh_err("edit: %s\n", r == -VFS_EFBIG ? "buffer full" : vfs_strerror(r)); break; }
        added++;
        b->dirty = 1;
    }
    return added;
}

static void split2(char *s, char **cmd, char **a1, char **a2) {
    *cmd = *a1 = *a2 = 0;
    char **slots[3] = { cmd, a1, a2 };
    for (int k = 0; k < 3; k++) {
        while (*s == ' ') s++;
        if (!*s) return;
        *slots[k] = s;
        while (*s && *s != ' ') s++;
        if (*s) *s++ = 0;
    }
}

int cmd_edit(int argc, char **argv) {
    if (argc != 2) { sh_err("usage: edit FILE\n"); return 1; }
    if (!sh_fs_ready("edit")) return 1;
    if (!sh_out_is_console()) { sh_err("edit: is interactive; it cannot be redirected\n"); return 1; }
    const char *path = argv[1];
    struct buffer b;
    memset(&b, 0, sizeof b);
    int r = load(&b, path);
    if (r < 0) { sh_perror("edit", path, r); buf_free(&b); return 1; }
    char *in = kmalloc(SH_LINE_MAX);
    if (!in) { buf_free(&b); return 1; }
    sh_printf("editing %s: %s%d lines, %lu bytes%s. Type 'h' for help, 'p' to print, 'q' to quit.\n",
              path, r == 1 ? "new file, " : "", b.n, (uint64_t)b.bytes,
              b.no_final_newline ? " (no newline at end of file; one will be added)" : "");
    for (;;) {
        int n = sh_read_line("\x1b[93medit\x1b[0m> ", in, SH_LINE_MAX - 1);
        if (n < 0) { sh_puts("(use q to quit)\n"); continue; }
        char *cmd, *a1, *a2;
        split2(in, &cmd, &a1, &a2);
        if (!cmd) continue;
        if (!strcmp(cmd, "h") || !strcmp(cmd, "help") || !strcmp(cmd, "?")) { edit_help(); continue; }
        if (!strcmp(cmd, "p") || !strcmp(cmd, "l")) {
            if (!b.n) { sh_puts("(empty)\n"); continue; }
            int from = a1 ? line_no(a1, &b) : 1, to = a2 ? line_no(a2, &b) : a1 ? from : b.n;
            if (from < 1 || to < from || to > b.n) { sh_err("edit: lines must be within 1..%d\n", b.n); continue; }
            sh_pager_begin();
            for (int i = from; i <= to && !sh_interrupted(); i++) sh_printf("%5d  %s\n", i, b.line[i - 1]);
            sh_pager_end();
            continue;
        }
        if (!strcmp(cmd, "a")) { input_lines(&b, b.n, in); continue; }
        if (!strcmp(cmd, "i")) {
            int at = line_no(a1, &b);
            if (at < 1 || at > b.n + 1) { sh_err("edit: usage: i N (1..%d)\n", b.n + 1); continue; }
            input_lines(&b, at - 1, in);
            continue;
        }
        if (!strcmp(cmd, "d")) {
            int from = line_no(a1, &b), to = a2 ? line_no(a2, &b) : from;
            if (from < 1 || to < from || to > b.n) { sh_err("edit: usage: d N [M] (1..%d)\n", b.n); continue; }
            for (int i = to; i >= from; i--) buf_delete(&b, i - 1);
            b.dirty = 1;
            sh_printf("deleted %d line%s\n", to - from + 1, to == from ? "" : "s");
            continue;
        }
        if (!strcmp(cmd, "r")) {
            int at = line_no(a1, &b);
            if (at < 1 || at > b.n) { sh_err("edit: usage: r N (1..%d)\n", b.n); continue; }
            sh_printf("%5d  %s\n", at, b.line[at - 1]);
            char prompt[24];
            ksnprintf(prompt, sizeof prompt, "%5d* ", at);
            int k = sh_read_line(prompt, in, SH_LINE_MAX - 1);
            if (k < 0) { sh_puts("(unchanged)\n"); continue; }
            buf_delete(&b, at - 1);
            if (buf_insert(&b, at - 1, in, (size_t)k) < 0) sh_err("edit: buffer full; line %d deleted\n", at);
            b.dirty = 1;
            continue;
        }
        if (!strcmp(cmd, "w") || !strcmp(cmd, "wq")) {
            r = save(&b, path);
            if (r < 0) { sh_perror("edit", path, r); continue; }
            sh_printf("wrote %d lines, %lu bytes to %s\n", b.n, (uint64_t)b.bytes, path);
            if (!strcmp(cmd, "wq")) break;
            continue;
        }
        if (!strcmp(cmd, "q")) {
            if (b.dirty) { sh_err("edit: unsaved changes: 'w' to save, 'q!' to discard\n"); continue; }
            break;
        }
        if (!strcmp(cmd, "q!")) break;
        sh_err("edit: unknown command '%s' (h for help)\n", cmd);
    }
    kfree(in);
    buf_free(&b);
    return 0;
}
