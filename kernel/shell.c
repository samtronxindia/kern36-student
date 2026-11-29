/* kern36 kernel shell: a line editor with history and tab completion, a small command
 * language (quoting, `;`, `>` and `>>` redirection, scripts), and built-in commands.
 *
 * Everything here runs in kernel mode. Commands are plain C functions in tables grouped by
 * category (system/shell commands here, file/text/disk commands in shell_fs.c, the line
 * editor in shell_edit.c). Input comes from the PS/2 keyboard and, when a UART exists, from
 * the serial port, so the same shell works on screen and over serial. Output uses ANSI
 * escape sequences, which both the framebuffer console and a serial terminal understand.
 *
 * Command output goes through sh_write()/sh_printf() rather than kprintf, so that it can be
 * redirected into a file and paged; error messages use sh_err() and always reach the
 * console, like stderr. */
#include <kernel/shell.h>
#include <kernel/shell_internal.h>
#include <kernel/acpi.h>
#include <kernel/console.h>
#include <kernel/io.h>
#include <kernel/keyboard.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/serial.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#include <kernel/vfs.h>
#include <kernel/file.h>
#include <kernel/tty.h>

#define HIST_MAX 16
#define SCRIPT_DEPTH_MAX 8
#define SCRIPT_SIZE_MAX (256u * 1024)

static const struct boot_info *boot;

/* ---- input ---------------------------------------------------------------------- */

/* Keys typed while a command polls for Ctrl+C are kept here for the line editor. */
static char pushback[64];
static unsigned pb_head, pb_tail;
static int intr; /* Ctrl+C seen while the current command line runs */

static int hw_getc(void) {
    int c = keyboard_getchar();
    if (c >= 0) return c;
    c = serial_getc();
    if (c >= 0) {
        if (c == '\r') return '\n';
        if (c == 0x7f) return '\b'; /* terminals send DEL for Backspace */
        return c;
    }
    return -1;
}

static int raw_getc(void) {
    for (;;) {
        if (pb_tail != pb_head) return (unsigned char)pushback[pb_tail++ % sizeof pushback];
        int c = hw_getc();
        if (c >= 0) return c;
        cpu_halt(); /* the 1 kHz timer tick wakes us to poll the UART again */
    }
}

static int intr_reported; /* "cmd: interrupted" printed for this command line */

int sh_interrupted_msg(const char *cmd) {
    if (!sh_interrupted()) return 0;
    if (!intr_reported) sh_err("%s: interrupted\n", cmd);
    intr_reported = 1;
    return 1;
}

int sh_interrupted(void) {
    if (intr) return 1;
    for (int i = 0; i < 32; i++) {
        int c = hw_getc();
        if (c < 0) break;
        if (c == 3) { intr = 1; break; }
        if (pb_head - pb_tail < sizeof pushback) pushback[pb_head++ % sizeof pushback] = (char)c;
    }
    return intr;
}

/* Special keys are returned as values above the ASCII range. */
enum { K_UP = 0x100, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DEL };

/* Decode the escape sequences the keyboard driver (and serial terminals) produce. */
static int get_key(void) {
    int c = raw_getc();
    if (c != 0x1b) return c;
    if (raw_getc() != '[') return 0;
    c = raw_getc();
    switch (c) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    }
    if (c >= '0' && c <= '9') { /* ESC [ n ~ */
        int n = c - '0', t;
        while ((t = raw_getc()) >= '0' && t <= '9') n = n * 10 + (t - '0');
        if (n == 3) return K_DEL;
        if (n == 1) return K_HOME;
        if (n == 4) return K_END;
    }
    return 0;
}

int sh_getkey(void) { return get_key(); }

static void screen_size(int *cols, int *rows) {
    *cols = 0; *rows = 0;
    console_get_size(cols, rows);
    if (*cols <= 0) *cols = 80; /* serial only: assume a classic terminal */
    if (*rows <= 0) *rows = 25;
}

/* ---- output --------------------------------------------------------------------- */

static int out_fd = -1;        /* redirection target, -1 = console */
static int out_failed;
static int script_depth;
static int pager_on, pager_quit, pager_lines, pager_col, pager_rows, pager_cols, pager_esc;

/* Write raw bytes to the console sinks (kprintf takes NUL-terminated chunks). */
static void console_out(const char *s, size_t len) {
    while (len) {
        size_t n = 0;
        while (n < len && n < 400 && s[n]) n++;
        if (n) kprintf("%.*s", (int)n, s);
        if (n < len && !s[n]) n++; /* skip NUL bytes */
        s += n; len -= n;
    }
}

int sh_out_is_console(void) { return out_fd < 0; }

void sh_pager_begin(void) {
    if (out_fd >= 0 || script_depth) return;
    screen_size(&pager_cols, &pager_rows);
    pager_on = 1; pager_quit = 0; pager_lines = 0; pager_col = 0; pager_esc = 0;
}
void sh_pager_end(void) { pager_on = 0; }

/* Returns 0 if the user asked to stop. */
static int pager_prompt(void) {
    kputs("\x1b[7m--More-- (space: page, enter: line, q: quit)\x1b[0m");
    int k = get_key();
    kputs("\r\x1b[K");
    if (k == 'q' || k == 'Q' || k == 3) { intr = 1; return 0; }
    pager_lines = k == '\n' ? pager_rows - 2 : 0;
    return 1;
}

void sh_write(const char *s, size_t len) {
    if (out_fd >= 0) {
        if (out_failed || !len) return;
        int64_t r = vfs_write(out_fd, s, len);
        if (r < 0 || (size_t)r != len) {
            out_failed = 1;
            sh_err("sh: write error on redirected output: %s\n",
                   vfs_strerror(r < 0 ? (int)r : -VFS_ENOSPC));
        }
        return;
    }
    if (!pager_on) { console_out(s, len); return; }
    if (pager_quit) return;
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (pager_esc) { if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) pager_esc = 0; continue; }
        if (c == 0x1b) { pager_esc = 1; continue; }
        if (c == '\n') { pager_lines++; pager_col = 0; }
        else if (c == '\t') pager_col = (pager_col + 8) & ~7;
        else if ((unsigned char)c >= 0x20) pager_col++;
        if (pager_col >= pager_cols) { pager_lines++; pager_col = 0; }
        if (pager_lines >= pager_rows - 1) {
            console_out(s + start, i + 1 - start);
            start = i + 1;
            if (!pager_prompt()) { pager_quit = 1; return; }
        }
    }
    console_out(s + start, len - start);
}

void sh_puts(const char *s) { sh_write(s, strlen(s)); }

int sh_printf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    sh_write(buf, strlen(buf));
    return n;
}

int sh_err(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kputs(buf);
    return n;
}

/* ---- helpers -------------------------------------------------------------------- */

int sh_parse_u64(const char *s, uint64_t *out) {
    uint64_t v = 0;
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    if (!*s) return -1;
    for (; *s; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else return -1;
        if (v > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) return -1; /* overflow */
        v = v * (uint64_t)base + (uint64_t)d;
    }
    *out = v;
    return 0;
}

int sh_getopts(int argc, char **argv, const char *spec, struct sh_opts *o, const char *usage) {
    memset(o, 0, sizeof *o);
    int only_ops = 0;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (only_ops || a[0] != '-' || !a[1]) {
            if (o->nops < SH_ARG_MAX) o->ops[o->nops++] = a;
            continue;
        }
        if (!strcmp(a, "--")) { only_ops = 1; continue; }
        if (a[1] >= '0' && a[1] <= '9' && strchr(spec, 'n')) { o->on['n'] = 1; o->val['n'] = a + 1; continue; }
        for (int j = 1; a[j]; j++) {
            unsigned char c = (unsigned char)a[j];
            const char *p = c < 128 && c != ':' ? strchr(spec, c) : 0;
            if (!p) {
                sh_err("%s: invalid option -- '%c'\nusage: %s %s\n", argv[0], c, argv[0], usage);
                return -1;
            }
            o->on[c] = 1;
            if (p[1] == ':') {
                if (a[j + 1]) o->val[c] = a + j + 1;
                else if (i + 1 < argc) o->val[c] = argv[++i];
                else {
                    sh_err("%s: option requires an argument -- '%c'\nusage: %s %s\n", argv[0], c, argv[0], usage);
                    return -1;
                }
                break;
            }
        }
    }
    return 0;
}

int sh_fs_ready(const char *cmd) {
    if (vfs_root_mounted()) return 1;
    sh_err("%s: no filesystem mounted; see 'help mkfs'\n", cmd);
    return 0;
}

void sh_perror(const char *cmd, const char *path, int err) {
    if (err == -VFS_ENODEV && !vfs_root_mounted()) { sh_fs_ready(cmd); return; }
    if (path) sh_err("%s: %s: %s\n", cmd, path, vfs_strerror(err));
    else sh_err("%s: %s\n", cmd, vfs_strerror(err));
}

void sh_fmt_human(uint64_t bytes, char *buf, size_t cap) {
    static const char units[] = "BKMGTPE";
    int u = 0;
    uint64_t v = bytes, rem = 0;
    while (v >= 1024 && u < 6) { rem = v % 1024; v /= 1024; u++; }
    if (u == 0) { ksnprintf(buf, cap, "%luB", v); return; }
    if (v < 10) {
        uint64_t tenth = (rem * 10 + 1023) / 1024; /* round up like GNU */
        if (tenth >= 10) { v++; tenth = 0; }
        if (v < 10) { ksnprintf(buf, cap, "%lu.%lu%c", v, tenth, units[u]); return; }
    } else if (rem) v++;
    ksnprintf(buf, cap, "%lu%c", v, units[u]);
}

/* Civil date from days since 1970-01-01 (H. Hinnant's civil_from_days). */
static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

void sh_fmt_time(uint64_t ns, char *buf, size_t cap, int full) {
    uint64_t s = ns / 1000000000ull;
    int64_t y;
    unsigned mo, d;
    civil_from_days((int64_t)(s / 86400), &y, &mo, &d);
    unsigned hh = (unsigned)(s % 86400 / 3600), mm = (unsigned)(s % 3600 / 60), ss = (unsigned)(s % 60);
    if (full)
        ksnprintf(buf, cap, "%04ld-%02u-%02u %02u:%02u:%02u.%09lu +0000", y, mo, d, hh, mm, ss,
                  (uint64_t)(ns % 1000000000ull));
    else
        ksnprintf(buf, cap, "%04ld-%02u-%02u %02u:%02u", y, mo, d, hh, mm);
}

static uint8_t cmos_read(uint8_t reg) { outb(0x70, reg); io_wait(); return inb(0x71); }

/* ---- command tables (defined at the bottom) ------------------------------------- */

static const struct command sys_cmds[], shell_cmds[];
static const struct command_group groups[] = {
    { "Shell", shell_cmds },
    { "Files", sh_file_cmds },
    { "Text", sh_text_cmds },
    { "Disks", sh_disk_cmds },
    { "System", sys_cmds },
    { 0, 0 },
};

static const struct command *find_command(const char *name) {
    for (const struct command_group *g = groups; g->title; g++)
        for (const struct command *c = g->cmds; c->name; c++)
            if (!strcmp(c->name, name)) return c;
    return 0;
}

/* ---- line editor ---------------------------------------------------------------- */

static char hist[HIST_MAX][SH_LINE_MAX];
static int hist_count; /* total lines ever stored; entry i lives at i % HIST_MAX */
static int completion_on;

static int visible_width(const char *s) {
    int w = 0, esc = 0;
    for (; *s; s++) {
        if (esc) { if ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) esc = 0; continue; }
        if (*s == 0x1b) { esc = 1; continue; }
        w++;
    }
    return w;
}

static void redraw(const char *prompt, const char *buf, int len, int cur) {
    kprintf("\r%s%.*s\x1b[K", prompt, len, buf);
    if (len > cur) kprintf("\x1b[%dD", len - cur);
}

/* Tab completion: the first word of a command completes against command names, later
 * words against paths. One match is inserted (plus '/' or ' '), several are reduced to
 * their common prefix, and if that adds nothing they are listed below the line. */
#define COMPL_MAX 96
struct compl { char name[VFS_NAME_MAX + 2]; };

static int insert_text(char *buf, int *len, int *cur, int max, const char *s, size_t n) {
    if ((int)n > max - *len) n = (size_t)(max - *len);
    memmove(buf + *cur + n, buf + *cur, (size_t)(*len - *cur));
    memcpy(buf + *cur, s, n);
    *len += (int)n; *cur += (int)n;
    return (int)n;
}

/* Returns 1 if it printed a list (the redraw then reprints the prompt below it). */
static int complete(char *buf, int *len, int *cur, int max) {
    int ws = *cur;
    while (ws > 0 && buf[ws - 1] != ' ' && buf[ws - 1] != ';' && buf[ws - 1] != '>') ws--;
    int k = ws;
    while (k > 0 && buf[k - 1] == ' ') k--;
    int cmdpos = k == 0 || buf[k - 1] == ';';
    char word[SH_LINE_MAX];
    int wl = *cur - ws;
    memcpy(word, buf + ws, (size_t)wl);
    word[wl] = 0;

    struct compl *m = kmalloc(COMPL_MAX * sizeof *m);
    if (!m) return 0;
    int n = 0, more = 0;
    const char *prefix = word;
    if (cmdpos) {
        for (const struct command_group *g = groups; g->title; g++)
            for (const struct command *c = g->cmds; c->name; c++)
                if (!strncmp(c->name, word, (size_t)wl)) {
                    if (n < COMPL_MAX) { strlcpy(m[n].name, c->name, sizeof m[n].name); n++; }
                    else more = 1;
                }
    } else if (vfs_root_mounted()) {
        char *dir = kmalloc(VFS_PATH_MAX), *full = kmalloc(VFS_PATH_MAX);
        struct vfs_dirent *de = kmalloc(sizeof *de);
        const char *slash = 0;
        for (const char *p = word; *p; p++) if (*p == '/') slash = p;
        if (dir && full && de) {
            if (slash) {
                size_t dl = (size_t)(slash - word) + 1;
                memcpy(dir, word, dl);
                dir[dl] = 0;
                prefix = slash + 1;
            } else {
                strlcpy(dir, ".", VFS_PATH_MAX);
            }
            size_t pl = strlen(prefix);
            int fd = vfs_opendir(dir);
            while (fd >= 0 && vfs_readdir(fd, de) > 0) {
                if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) continue;
                if (de->name[0] == '.' && prefix[0] != '.') continue;
                if (strncmp(de->name, prefix, pl)) continue;
                if (n >= COMPL_MAX) { more = 1; continue; }
                size_t nl = strlcpy(m[n].name, de->name, sizeof m[n].name - 1);
                int isdir = de->type == VFS_S_IFDIR;
                if (de->type == VFS_S_IFLNK) {
                    struct vfs_stat st;
                    ksnprintf(full, VFS_PATH_MAX, "%s%s", slash ? dir : "", de->name);
                    isdir = vfs_stat(full, &st) == 0 && VFS_S_ISDIR(st.mode);
                }
                if (isdir) { m[n].name[nl] = '/'; m[n].name[nl + 1] = 0; }
                n++;
            }
            if (fd >= 0) vfs_closedir(fd);
        }
        kfree(dir); kfree(full); kfree(de);
    }
    int listed = 0;
    size_t pl = strlen(prefix);
    if (n == 1) {
        const char *rest = m[0].name + pl;
        insert_text(buf, len, cur, max, rest, strlen(rest));
        size_t ml = strlen(m[0].name);
        if (!ml || m[0].name[ml - 1] != '/') insert_text(buf, len, cur, max, " ", 1);
    } else if (n > 1) {
        size_t common = strlen(m[0].name);
        for (int i = 1; i < n; i++) {
            size_t j = 0;
            while (j < common && m[i].name[j] == m[0].name[j]) j++;
            common = j;
        }
        if (common > pl) {
            insert_text(buf, len, cur, max, m[0].name + pl, common - pl);
        } else {
            int cols, rows, w = 0;
            screen_size(&cols, &rows);
            for (int i = 0; i < n; i++) { int l = (int)strlen(m[i].name); if (l > w) w = l; }
            w += 2;
            int per = cols / w > 0 ? cols / w : 1;
            kputs("\n");
            for (int i = 0; i < n; i++)
                kprintf("%-*s%s", w, m[i].name, (i % per == per - 1 || i == n - 1) ? "\n" : "");
            if (more) kputs("(more matches not shown)\n");
            listed = 1;
        }
    }
    kfree(m);
    return listed;
}

/* Reads one line into buf (NUL terminated, no newline). Returns length, or -1 on Ctrl+C. */
int sh_read_line(const char *prompt, char *buf, int max) {
    int cols, rows;
    screen_size(&cols, &rows);
    int pw = visible_width(prompt);
    /* Keep the line on one screen row so redraw never has to deal with wrapping. */
    if (max > SH_LINE_MAX - 1) max = SH_LINE_MAX - 1;
    if (max > cols - pw - 1) max = cols - pw - 1;
    if (max < 8) max = 8;

    int len = 0, cur = 0, hpos = hist_count;
    static char saved[SH_LINE_MAX]; /* the line being typed while browsing history */
    buf[0] = 0;
    kputs(prompt);
    for (;;) {
        int k = get_key();
        switch (k) {
        case '\n':
            kputs("\n");
            buf[len] = 0;
            return len;
        case 3: /* Ctrl+C */
            kputs("^C\n");
            buf[0] = 0;
            return -1;
        case 12: /* Ctrl+L */
            console_clear();
            kputs("\x1b[2J\x1b[H");
            break;
        case '\t':
            if (!completion_on) continue;
            complete(buf, &len, &cur, max); /* a printed list ends with a newline */
            break;
        case '\b':
            if (cur == 0) continue;
            memmove(buf + cur - 1, buf + cur, (size_t)(len - cur));
            cur--; len--;
            break;
        case K_DEL: case 4: /* Delete, Ctrl+D */
            if (cur == len) continue;
            memmove(buf + cur, buf + cur + 1, (size_t)(len - cur - 1));
            len--;
            break;
        case K_LEFT:  if (cur > 0) cur--; break;
        case K_RIGHT: if (cur < len) cur++; break;
        case K_HOME: case 1: cur = 0; break;   /* Ctrl+A */
        case K_END:  case 5: cur = len; break; /* Ctrl+E */
        case 21: len = cur = 0; break;         /* Ctrl+U */
        case 11: len = cur; break;             /* Ctrl+K */
        case K_UP: case K_DOWN: {
            int oldest = hist_count > HIST_MAX ? hist_count - HIST_MAX : 0;
            int n = hpos + (k == K_UP ? -1 : 1);
            if (n < oldest || n > hist_count) continue;
            if (hpos == hist_count) { memcpy(saved, buf, (size_t)len); saved[len] = 0; }
            hpos = n;
            const char *src = hpos == hist_count ? saved : hist[hpos % HIST_MAX];
            len = (int)strnlen(src, (size_t)max);
            memcpy(buf, src, (size_t)len);
            cur = len;
            break;
        }
        default:
            if (k < 0x20 || k > 0x7e || len >= max) continue;
            memmove(buf + cur + 1, buf + cur, (size_t)(len - cur));
            buf[cur++] = (char)k;
            len++;
            break;
        }
        redraw(prompt, buf, len, cur);
    }
}

static void hist_add(const char *line) {
    if (hist_count && !strcmp(hist[(hist_count - 1) % HIST_MAX], line)) return;
    strlcpy(hist[hist_count % HIST_MAX], line, SH_LINE_MAX);
    hist_count++;
}

/* ---- parsing and execution ------------------------------------------------------ */

enum { T_WORD, T_SEMI, T_OUT, T_APPEND };
struct token { int type; char *s; };
#define TOK_MAX 64

/* Split a line into words and operators. Quoting: '...' is literal, "..." allows \" and
 * \\, a backslash outside quotes escapes the next character. An unquoted # at the start of
 * a word starts a comment. Returns the token count, or -1 after printing a syntax error. */
static int tokenize(const char *p, char *wbuf, struct token *t) {
    int n = 0;
    char *out = wbuf;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') break;
        if (n >= TOK_MAX) { sh_err("sh: too many words on one line\n"); return -1; }
        if (*p == ';') { t[n++] = (struct token){ T_SEMI, 0 }; p++; continue; }
        if (*p == '>') {
            if (p[1] == '>') { t[n++] = (struct token){ T_APPEND, 0 }; p += 2; }
            else { t[n++] = (struct token){ T_OUT, 0 }; p++; }
            continue;
        }
        char *start = out;
        while (*p && *p != ' ' && *p != '\t' && *p != ';' && *p != '>') {
            if (*p == '\\' && p[1]) { *out++ = p[1]; p += 2; }
            else if (*p == '\'') {
                p++;
                while (*p && *p != '\'') *out++ = *p++;
                if (!*p) { sh_err("sh: syntax error: unterminated quote\n"); return -1; }
                p++;
            } else if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) p++;
                    *out++ = *p++;
                }
                if (!*p) { sh_err("sh: syntax error: unterminated quote\n"); return -1; }
                p++;
            } else *out++ = *p++;
        }
        *out++ = 0;
        t[n++] = (struct token){ T_WORD, start };
    }
    return n;
}

static int run_command(int argc, char **argv, const char *redir, int append) {
    const struct command *c = find_command(argv[0]);
    if (!c) {
        sh_err("%s: command not found (try 'help')\n", argv[0]);
        return 127;
    }
    int saved_fd = out_fd, saved_failed = out_failed, fd = -1;
    if (redir) {
        if (!vfs_root_mounted()) { sh_fs_ready("sh"); return 1; }
        fd = vfs_open(redir, VFS_O_WRONLY | VFS_O_CREAT | (append ? VFS_O_APPEND : VFS_O_TRUNC), 0644);
        if (fd < 0) { sh_perror("sh", redir, fd); return 1; }
        out_fd = fd;
        out_failed = 0;
    }
    int r = c->fn(argc, argv);
    if (fd >= 0) {
        vfs_close(fd);
        out_fd = saved_fd;
        out_failed = saved_failed;
    }
    sh_pager_end();
    return r;
}

int sh_exec_line(const char *line) {
    if (strnlen(line, SH_LINE_MAX) >= SH_LINE_MAX) { sh_err("sh: line too long\n"); return 1; }
    char *wbuf = kmalloc(SH_LINE_MAX * 2);
    struct token *t = kmalloc(TOK_MAX * sizeof *t);
    if (!wbuf || !t) { kfree(wbuf); kfree(t); sh_err("sh: out of memory\n"); return 1; }
    int n = tokenize(line, wbuf, t), status = 0;
    for (int i = 0; n > 0 && i < n && !intr;) {
        char *argv[SH_ARG_MAX + 1];
        int argc = 0, append = 0, bad = 0;
        const char *redir = 0;
        for (; i < n && t[i].type != T_SEMI; i++) {
            if (t[i].type == T_WORD) {
                if (argc >= SH_ARG_MAX) { sh_err("sh: too many arguments (max %d)\n", SH_ARG_MAX); bad = 1; }
                else argv[argc++] = t[i].s;
            } else {
                if (i + 1 >= n || t[i + 1].type != T_WORD) {
                    sh_err("sh: syntax error: '%s' needs a file name\n", t[i].type == T_APPEND ? ">>" : ">");
                    bad = 1;
                } else if (redir) {
                    sh_err("sh: only one output redirection per command\n");
                    bad = 1;
                } else {
                    redir = t[i + 1].s;
                    append = t[i].type == T_APPEND;
                }
                i++;
            }
        }
        i++; /* skip ';' */
        argv[argc] = 0;
        if (bad) { status = 2; break; }
        if (!argc) {
            if (redir) { sh_err("sh: syntax error: redirection without a command\n"); status = 2; break; }
            continue;
        }
        status = run_command(argc, argv, redir, append);
    }
    if (n < 0) status = 2;
    kfree(wbuf);
    kfree(t);
    return status;
}

int sh_run_script(const char *path, int quiet_missing) {
    if (script_depth >= SCRIPT_DEPTH_MAX) {
        sh_err("sh: %s: scripts nested too deeply (max %d)\n", path, SCRIPT_DEPTH_MAX);
        return 1;
    }
    if (!sh_fs_ready("sh")) return 1;
    struct vfs_stat st;
    int r = vfs_stat(path, &st);
    if (r < 0) { if (!(quiet_missing && r == -VFS_ENOENT)) sh_perror("sh", path, r); return 1; }
    if (VFS_S_ISDIR(st.mode)) { sh_perror("sh", path, -VFS_EISDIR); return 1; }
    if (st.size > SCRIPT_SIZE_MAX) { sh_err("sh: %s: script too large (max %u KiB)\n", path, SCRIPT_SIZE_MAX / 1024); return 1; }
    int fd = vfs_open(path, VFS_O_RDONLY, 0);
    if (fd < 0) { sh_perror("sh", path, fd); return 1; }
    char *text = kmalloc(st.size + 1);
    if (!text) { vfs_close(fd); sh_err("sh: out of memory\n"); return 1; }
    int64_t got = 0;
    while ((uint64_t)got < st.size) {
        int64_t k = vfs_read(fd, text + got, st.size - (uint64_t)got);
        if (k < 0) { sh_perror("sh", path, (int)k); vfs_close(fd); kfree(text); return 1; }
        if (!k) break;
        got += k;
    }
    vfs_close(fd); /* closed before running, so the script may modify or delete itself */
    text[got] = 0;
    script_depth++;
    int status = 0, lineno = 0;
    char *p = text;
    while (*p && !intr) {
        char *e = p;
        while (*e && *e != '\n') e++;
        char save = *e;
        *e = 0;
        lineno++;
        size_t l = (size_t)(e - p);
        if (l && p[l - 1] == '\r') p[--l] = 0;
        if (l >= SH_LINE_MAX) sh_err("sh: %s:%d: line too long, skipped\n", path, lineno);
        else if (l) status = sh_exec_line(p);
        if (!save) break;
        p = e + 1;
    }
    if (intr) sh_err("sh: %s: interrupted at line %d\n", path, lineno);
    script_depth--;
    kfree(text);
    return status;
}

/* ---- shell commands ------------------------------------------------------------- */

static void help_group(const struct command_group *g, int cols) {
    sh_printf("\x1b[93m%s:\x1b[0m", g->title);
    int col = (int)strlen(g->title) + 1;
    for (const struct command *c = g->cmds; c->name; c++) {
        int w = (int)strlen(c->name) + 1;
        if (col + w > cols - 1) { sh_puts("\n       "); col = 7; }
        sh_printf(" \x1b[96m%s\x1b[0m", c->name);
        col += w;
    }
    sh_puts("\n");
}

static int cmd_help(int argc, char **argv) {
    int cols, rows;
    screen_size(&cols, &rows);
    if (argc == 2 && strcmp(argv[1], "-a")) {
        const struct command *c = find_command(argv[1]);
        if (!c) { sh_err("help: no command '%s'\n", argv[1]); return 1; }
        sh_printf("usage: %s %s\n  %s\n", c->name, c->args, c->help);
        if (c->details) sh_printf("%s\n", c->details);
        return 0;
    }
    if (argc == 2) { /* help -a: everything, paged */
        sh_pager_begin();
        for (const struct command_group *g = groups; g->title && !intr; g++) {
            sh_printf("\x1b[93m%s\x1b[0m\n", g->title);
            for (const struct command *c = g->cmds; c->name; c++) {
                char left[40];
                ksnprintf(left, sizeof left, "%s %s", c->name, c->args);
                sh_printf("  \x1b[96m%-26s\x1b[0m %s\n", left, c->help);
            }
        }
        sh_pager_end();
        return 0;
    }
    if (argc > 2) { sh_err("usage: help [-a | COMMAND]\n"); return 1; }
    for (const struct command_group *g = groups; g->title; g++) help_group(g, cols);
    sh_puts("'help CMD' for usage, 'help -a' for all descriptions. Syntax: cmd args > file,\n"
            "cmd >> file, a ; b, \"quoted args\". Keys: Tab completes, arrows edit/recall history,\n"
            "Ctrl+C cancels or interrupts, Ctrl+L clears, Ctrl+U erases the line.\n");
    return 0;
}

static int cmd_source(int argc, char **argv) {
    if (argc != 2) { sh_err("usage: %s FILE\n", argv[0]); return 1; }
    return sh_run_script(argv[1], 0);
}

static int cmd_clear(int argc, char **argv) {
    (void)argc; (void)argv;
    console_clear();
    kputs("\x1b[2J\x1b[H"); /* for a serial terminal */
    return 0;
}

static int cmd_echo(int argc, char **argv) {
    int i = 1, nl = 1;
    if (argc > 1 && !strcmp(argv[1], "-n")) { nl = 0; i++; }
    for (int first = i; i < argc; i++) sh_printf("%s%s", i > first ? " " : "", argv[i]);
    if (nl) sh_puts("\n");
    return 0;
}

static int cmd_history(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = hist_count > HIST_MAX ? hist_count - HIST_MAX : 0; i < hist_count; i++)
        sh_printf("%4d  %s\n", i + 1, hist[i % HIST_MAX]);
    return 0;
}

static int cmd_sleep(int argc, char **argv) {
    uint64_t s;
    if (argc != 2 || sh_parse_u64(argv[1], &s) || s > 3600) {
        sh_err("usage: sleep <seconds>\n");
        return 1;
    }
    for (uint64_t ms = 0; ms < s * 1000; ms += 10) {
        if (sh_interrupted()) return 130;
        timer_sleep_ms(10);
    }
    return 0;
}

/* ---- system commands ------------------------------------------------------------ */

static int cmd_uname(int argc, char **argv) {
    (void)argc; (void)argv;
    sh_printf("kern36 0.2 x86_64 (built " __DATE__ " " __TIME__ ")\n");
    return 0;
}

/* Flush and cleanly unmount the root filesystem before reboot/halt. */
static void shutdown_fs(void) {
    if (!vfs_root_mounted()) return;
    if (vfs_umount("/") < 0) vfs_sync();
}

static int cmd_colors(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < 8; i++) sh_printf("\x1b[%dm color%d \x1b[0m", 30 + i, i);
    sh_puts("\n");
    for (int i = 0; i < 8; i++) sh_printf("\x1b[%dm color%d \x1b[0m", 90 + i, i + 8);
    sh_puts("\n");
    return 0;
}

static int cmd_mem(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t total = pmm_total_bytes(), free = pmm_free_bytes();
    sh_printf("physical memory: %lu MiB total, %lu MiB used, %lu MiB free\n",
            total >> 20, (total - free) >> 20, free >> 20);
    sh_printf("kernel image:    %lu KiB at phys 0x%lx, virt 0x%lx\n", boot->kernel_size >> 10,
            boot->kernel_phys_base, boot->kernel_virt_base);
    return 0;
}

static int cmd_mmap(int argc, char **argv) {
    (void)argc; (void)argv;
    static const char *names[] = { "?", "usable", "reserved", "acpi-reclaim", "acpi-nvs", "bad",
                                   "bootloader", "kernel", "framebuffer", "efi-runtime", "mmio" };
    for (uint64_t i = 0; i < boot->mmap_count; i++) {
        const struct boot_mmap_entry *e = &boot->mmap[i];
        sh_printf("  %016lx-%016lx %10lu KiB  %s\n", e->base, e->base + e->length - 1,
                e->length >> 10, e->type < sizeof names / sizeof names[0] ? names[e->type] : "?");
    }
    return 0;
}

static int cmd_uptime(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t ms = timer_ns() / 1000000;
    sh_printf("up %lu:%02lu:%02lu.%03lu (%lu timer ticks)\n", ms / 3600000, ms / 60000 % 60,
            ms / 1000 % 60, ms % 1000, timer_ticks());
    return 0;
}

static int cmd_date(int argc, char **argv) {
    (void)argc; (void)argv;
    /* CMOS real-time clock: wait out an update in progress, then read twice until stable. */
    uint8_t t[6], prev[6];
    const uint8_t regs[6] = { 0x00, 0x02, 0x04, 0x07, 0x08, 0x09 }; /* s m h day mon year */
    int tries = 0;
    do {
        memcpy(prev, t, sizeof t);
        for (int w = 0; w < 100000 && (cmos_read(0x0A) & 0x80); w++) ;
        for (int i = 0; i < 6; i++) t[i] = cmos_read(regs[i]);
    } while ((tries++ == 0 || memcmp(prev, t, sizeof t)) && tries < 5);
    uint8_t status_b = cmos_read(0x0B);
    int pm = t[2] & 0x80;
    t[2] &= 0x7f;
    if (!(status_b & 0x04)) /* values are BCD */
        for (int i = 0; i < 6; i++) t[i] = (uint8_t)((t[i] & 0x0f) + (t[i] >> 4) * 10);
    if (!(status_b & 0x02)) t[2] = (uint8_t)(t[2] % 12 + (pm ? 12 : 0)); /* 12-hour mode */
    sh_printf("20%02u-%02u-%02u %02u:%02u:%02u (hardware clock, usually UTC)\n",
            t[5], t[4], t[3], t[2], t[1], t[0]);
    return 0;
}

static int cmd_cpuinfo(int argc, char **argv) {
    (void)argc; (void)argv;
    uint32_t a, b, c, d, max_ext;
    char vendor[13] = { 0 }, brand[49] = { 0 };
    cpuid(0, 0, &a, &b, &c, &d);
    memcpy(vendor, &b, 4); memcpy(vendor + 4, &d, 4); memcpy(vendor + 8, &c, 4);
    cpuid(0x80000000, 0, &max_ext, &b, &c, &d);
    if (max_ext >= 0x80000004)
        for (uint32_t i = 0; i < 3; i++) {
            uint32_t r[4];
            cpuid(0x80000002 + i, 0, &r[0], &r[1], &r[2], &r[3]);
            memcpy(brand + i * 16, r, 16);
        }
    const char *name = brand;
    while (*name == ' ') name++;
    cpuid(1, 0, &a, &b, &c, &d);
    uint32_t family = (a >> 8 & 0xf) + (a >> 20 & 0xff), model = (a >> 4 & 0xf) | (a >> 12 & 0xf0);
    sh_printf("vendor:   %s\nmodel:    %s\nfamily %u model %u stepping %u\n", vendor,
            *name ? name : "(no brand string)", family, model, a & 0xf);
    sh_printf("features:%s%s%s%s%s%s%s\n", d & (1u << 9) ? " apic" : "", c & (1u << 21) ? " x2apic" : "",
            d & (1u << 25) ? " sse" : "", d & (1u << 26) ? " sse2" : "", c & (1u << 28) ? " avx" : "",
            c & (1u << 24) ? " tsc-deadline" : "", c & (1u << 31) ? " hypervisor" : "");
    return 0;
}

static int cmd_lspci(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_get_device(i);
        const char *vendor = pci_vendor_name(d->vendor_id);
        sh_printf("%02x:%02x.%x  %04x:%04x  %02x.%02x.%02x  %s%s%s%s\n", d->bus, d->dev, d->func,
                d->vendor_id, d->device_id, d->class_code, d->subclass, d->prog_if,
                pci_class_name(d), vendor ? " (" : "", vendor ? vendor : "", vendor ? ")" : "");
    }
    sh_printf("%d device function(s)\n", pci_device_count());
    return 0;
}

static int cmd_acpi(int argc, char **argv) {
    (void)argc; (void)argv;
    static const char *sigs[] = { "FACP", "APIC", "HPET", "MCFG", "SSDT", "DMAR", "BGRT", "WAET",
                                  "ECDT", "FPDT", "LPIT", "TPM2", "UEFI", "DBG2", "NHLT", "BOOT" };
    int found = 0;
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
        for (int n = 0;; n++) {
            const struct acpi_sdt_header *h = acpi_find_table(sigs[i], n);
            if (!h) break;
            sh_printf("  %.4s  rev %-2u %6u bytes  OEM %.6s %.8s\n", h->signature, h->revision,
                    h->length, h->oem_id, h->oem_table_id);
            found++;
        }
    sh_printf("%d table(s) (from a list of well-known signatures)\n", found);
    return 0;
}

static int cmd_fbinfo(int argc, char **argv) {
    (void)argc; (void)argv;
    int cols = 0, rows = 0;
    console_get_size(&cols, &rows);
    sh_printf("framebuffer: %ux%u, %u bpp, pitch %u bytes, at phys 0x%lx\n", boot->fb.width,
            boot->fb.height, boot->fb.bpp, boot->fb.pitch, boot->fb.phys_addr);
    sh_printf("text grid:   %d columns x %d rows\n", cols, rows);
    return 0;
}

static int cmd_font(int argc, char **argv) {
    uint64_t n;
    if (argc != 2 || sh_parse_u64(argv[1], &n) || n < 1 || n > 4) {
        sh_err("usage: font <1-4>   (text size multiplier)\n");
        return 1;
    }
    if (console_set_font_scale((int)n) < 0) { sh_err("font: that size does not fit\n"); return 1; }
    return 0;
}




static int cmd_crash(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "yes")) {
        sh_printf("Deliberately triggers a page fault to show the kernel's exception dump.\n"
                "The system halts afterwards. Run 'crash yes' to do it.\n");
        return 1;
    }
    *(volatile uint64_t *)0xdead0000 = 1;
    return 0;
}

static int cmd_reboot(int argc, char **argv) {
    (void)argc; (void)argv;
    shutdown_fs();
    sh_printf("rebooting...\n");
    irq_disable();
    outb(0xCF9, 0x02); io_wait();
    outb(0xCF9, 0x06);                 /* chipset reset control register (Intel PCH, QEMU) */
    timer_udelay(50000);
    for (int i = 0; i < 100000 && (inb(0x64) & 0x02); i++) ;
    outb(0x64, 0xFE);                  /* fallback: pulse CPU reset through the i8042 */
    timer_udelay(50000);
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) null_idt = { 0, 0 };
    __asm__ volatile("lidt %0; int3" : : "m"(null_idt)); /* last resort: triple fault */
    for (;;) cpu_halt();
    __builtin_unreachable();
}

static int cmd_halt(int argc, char **argv) {
    (void)argc; (void)argv;
    shutdown_fs();
    sh_printf("System halted. It is safe to power off.\n");
    irq_disable();
    for (;;) cpu_halt();
    __builtin_unreachable();
}


static const struct command shell_cmds[] = {
    { "help",    "[-a | CMD]", "list commands; details for one command", cmd_help, 0 },
    { "sh",      "FILE",      "run a script (one command line per line, # comments)", cmd_source,
      "  Lines run as if typed; errors do not stop the script, Ctrl+C does.\n"
      "  /etc/rc is run this way at boot if it exists." },
    { "source",  "FILE",      "same as sh", cmd_source, 0 },
    { "echo",    "[-n] [text...]", "print text (-n: no newline)", cmd_echo, 0 },
    { "clear",   "",          "clear the screen", cmd_clear, 0 },
    { "history", "",          "recent commands", cmd_history, 0 },
    { "sleep",   "<seconds>", "wait (Ctrl+C interrupts)", cmd_sleep, 0 },
    { 0, 0, 0, 0, 0 },
};

static const struct command sys_cmds[] = {
    { "uname",   "",          "kernel name and build time", cmd_uname, 0 },
    { "cpuinfo", "",          "processor vendor, model and features", cmd_cpuinfo, 0 },
    { "mem",     "",          "physical memory usage", cmd_mem, 0 },
    { "mmap",    "",          "firmware memory map", cmd_mmap, 0 },
    { "lspci",   "",          "list PCI devices", cmd_lspci, 0 },
    { "acpi",    "",          "list ACPI tables", cmd_acpi, 0 },
    { "fbinfo",  "",          "screen resolution and text grid", cmd_fbinfo, 0 },
    { "font",    "<1-4>",     "change text size", cmd_font, 0 },
    { "colors",  "",          "show the colour palette", cmd_colors, 0 },
    { "date",    "",          "read the hardware clock", cmd_date, 0 },
    { "uptime",  "",          "time since boot", cmd_uptime, 0 },
    { "crash",   "yes",       "trigger a page fault (demo of the exception dump)", cmd_crash, 0 },
    { "reboot",  "",          "unmount filesystems and restart the machine", cmd_reboot, 0 },
    { "halt",    "",          "unmount filesystems and stop the CPU", cmd_halt, 0 },
    { 0, 0, 0, 0, 0 },
};

/* "kern36:/etc> " in colour; long directories are shortened to their tail. */
static void build_prompt(char *out, size_t cap) {
    char cwd[VFS_PATH_MAX];
    int cols, rows;
    screen_size(&cols, &rows);
    if (!vfs_root_mounted() || vfs_getcwd(cwd, sizeof cwd) < 0) {
        strlcpy(out, "\x1b[92mkern36\x1b[0m> ", cap);
        return;
    }
    size_t n = strlen(cwd), lim = (size_t)(cols / 3 > 12 ? cols / 3 : 12);
    const char *show = cwd, *dots = "";
    if (n > lim) { show = cwd + n - lim; dots = "..."; }
    ksnprintf(out, cap, "\x1b[92mkern36\x1b[0m:\x1b[94m%s%s\x1b[0m> ", dots, show);
}

void shell_run(const struct boot_info *bi) {
    static char line[SH_LINE_MAX];
    static char prompt[VFS_PATH_MAX + 64];
    boot = bi;
    io_set_boot_info(bi);
    /* Fallback path: no init program runs. If a terminal had taken the keyboard and the
     * serial port (an init that failed after opening the console), take them back. */
    tty_detach_input();
    kprintf("\nWelcome to \x1b[92mkern36\x1b[0m. Type \x1b[96mhelp\x1b[0m for a list of commands.\n");
    if (!keyboard_using_irq())
        kprintf("note: no interrupt-driven PS/2 keyboard; input is polled.\n");
    if (vfs_root_mounted()) {
        struct vfs_stat st;
        if (vfs_stat("/etc/motd", &st) == 0 && VFS_S_ISREG(st.mode)) sh_exec_line("cat /etc/motd");
        if (vfs_stat("/etc/rc", &st) == 0) {
            kprintf("running /etc/rc\n");
            intr = 0;
            intr_reported = 0;
            sh_run_script("/etc/rc", 1);
        }
    } else {
        kprintf("No filesystem is mounted: file commands are unavailable (see 'lsblk' and 'help mkfs').\n");
    }
    completion_on = 1;
    for (;;) {
        build_prompt(prompt, sizeof prompt);
        if (sh_read_line(prompt, line, SH_LINE_MAX - 1) <= 0) continue;
        hist_add(line);
        intr = 0;
        intr_reported = 0;
        sh_exec_line(line);
    }
}
