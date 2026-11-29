/* lineedit.c - the interactive line editor (like the kernel shell's, in user space).
 *
 * While a line is being typed the terminal is in RAW mode (termios: no ICANON, no ECHO,
 * no ISIG): every key arrives at once as bytes, nothing is echoed, and Ctrl+C is just
 * byte 3. The editor keeps the line in a buffer and redraws it after every key:
 *     "\r" prompt visible-part-of-line "\x1b[K" (erase the rest) "\x1b[<n>D" (cursor back)
 * Long lines scroll horizontally, so the line always fits on one screen row. Before a
 * command runs, the terminal's original (cooked) mode is restored.
 *
 * Keys: Left/Right, Home/End (also Ctrl+A/E), Delete, Backspace, Ctrl+B/F (char), Alt+B/F
 * and Ctrl+Left/Right (word), Ctrl+U (erase to start), Ctrl+K (erase to end), Ctrl+W
 * (erase word), Ctrl+L (clear screen), Up/Down and Ctrl+P/N (history), Tab (complete
 * commands and paths), Ctrl+C (cancel the line), Ctrl+D (end of input on an empty line,
 * else delete). History is kept in $HISTFILE (default ~/.sh_history). */
#include "sh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <pwd.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#define LINE_MAX_LEN 4096
#define HIST_MAX 500

int le_interrupted;
static int fd = -1;
static struct termios orig;
static int have_orig, raw_on;

/* ---- terminal modes ---------------------------------------------------------------------- */
int le_init(int f) {
    if (tcgetattr(f, &orig) < 0) return 0;
    fd = f;
    have_orig = 1;
    return 1;
}

static int raw_mode(void) {
    if (!have_orig) return -1;
    struct termios t = orig;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
    t.c_iflag &= ~(tcflag_t)(ICRNL | INLCR | IGNCR | IXON);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSADRAIN, &t) < 0) return -1;
    raw_on = 1;
    return 0;
}

void le_restore_terminal(void) {
    if (raw_on && have_orig) tcsetattr(fd, TCSADRAIN, &orig);
    raw_on = 0;
}

static void out(const char *s, size_t n) {
    while (n) {
        ssize_t w = write(2, s, n);
        if (w < 0) { if (errno == EINTR) continue; return; }
        s += w;
        n -= (size_t)w;
    }
}
static void outs(const char *s) { out(s, strlen(s)); }

static int columns(void) {
    struct winsize ws;
    if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    const char *c = var_get("COLUMNS");
    return c && atoi(c) > 10 ? atoi(c) : 80;
}

/* Width on screen, skipping ANSI escape sequences (ESC [ ... letter). */
static int visible_width(const char *s) {
    int w = 0, esc = 0;
    for (; *s; s++) {
        if (esc) { if ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) esc = 0; continue; }
        if (*s == 0x1b) { esc = 1; continue; }
        if ((*s & 0xc0) == 0x80) continue;   /* UTF-8 continuation byte */
        if (*s == '\n') { w = 0; continue; }
        w++;
    }
    return w;
}

/* ---- history --------------------------------------------------------------------------------- */
static char *hist[HIST_MAX];
static int hist_n;          /* entries in hist[] (oldest first) */
static int hist_total;      /* number of the next entry, for "history" numbering */

static const char *hist_file(void) {
    static char path[PATH_MAX];
    const char *h = var_get("HISTFILE");
    if (h) return *h ? h : 0;
    const char *home = var_get("HOME");
    if (!home || !*home) return 0;
    snprintf(path, sizeof path, "%s/.sh_history", strcmp(home, "/") ? home : "");
    return path;
}

static void hist_push(const char *line) {
    if (hist_n == HIST_MAX) {
        free(hist[0]);
        memmove(hist, hist + 1, sizeof *hist * (HIST_MAX - 1));
        hist_n--;
    }
    hist[hist_n++] = xstrdup(line);
    hist_total++;
}

void hist_add(const char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (!*line) return;
    if (hist_n && !strcmp(hist[hist_n - 1], line)) return;
    hist_push(line);
    const char *f = hist_file();
    if (!f) return;
    int h = open(f, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (h < 0) return;
    size_t l = strlen(line);
    if (write(h, line, l) == (ssize_t)l) { if (write(h, "\n", 1) != 1) {} }
    close(h);
}

void hist_load(void) {
    const char *f = hist_file();
    if (!f) return;
    FILE *fp = fopen(f, "re");
    if (!fp) return;
    char *line = 0;
    size_t cap = 0;
    ssize_t n;
    int lines = 0;
    while ((n = getline(&line, &cap, fp)) > 0) {
        if (line[n - 1] == '\n') line[n - 1] = 0;
        if (*line) { hist_push(line); lines++; }
    }
    free(line);
    fclose(fp);
    /* keep the file from growing forever: rewrite it with the entries we kept */
    if (lines > HIST_MAX * 2) {
        FILE *w = fopen(f, "we");
        if (w) {
            for (int i = 0; i < hist_n; i++) fprintf(w, "%s\n", hist[i]);
            fclose(w);
        }
    }
}

void hist_print(void) {
    int first = hist_total - hist_n + 1;
    for (int i = 0; i < hist_n; i++) printf("%5d  %s\n", first + i, hist[i]);
}

void hist_clear(void) {
    for (int i = 0; i < hist_n; i++) free(hist[i]);
    hist_n = 0;
    const char *f = hist_file();
    if (f) { int h = open(f, O_WRONLY | O_TRUNC | O_CLOEXEC); if (h >= 0) close(h); }
}

/* ---- the prompt ---------------------------------------------------------------------------- */
char *prompt_expand(const char *ps) {
    struct strbuf b = { 0, 0, 0 };
    sb_puts(&b, "");
    char tmp[PATH_MAX];
    for (const char *s = ps; *s; s++) {
        if (*s != '\\' || !s[1]) { sb_putc(&b, *s); continue; }
        s++;
        switch (*s) {
        case 'u': {
            struct passwd *pw = getpwuid(geteuid());
            const char *u = pw ? pw->pw_name : var_get("USER");
            sb_puts(&b, u ? u : "?");
            break;
        }
        case 'h': case 'H': {
            if (gethostname(tmp, sizeof tmp) < 0) strcpy(tmp, "kern36");
            if (*s == 'h') tmp[strcspn(tmp, ".")] = 0;
            sb_puts(&b, tmp);
            break;
        }
        case 'w': case 'W': {
            if (!getcwd(tmp, sizeof tmp)) { sb_puts(&b, "?"); break; }
            const char *home = var_get("HOME");
            size_t hl = home ? strlen(home) : 0;
            if (*s == 'W') {
                const char *base = strrchr(tmp, '/');
                if (home && !strcmp(tmp, home) && hl > 1) sb_puts(&b, "~");
                else sb_puts(&b, base && base[1] ? base + 1 : tmp);
            } else if (home && hl > 1 && !strncmp(tmp, home, hl) && (tmp[hl] == '/' || !tmp[hl])) {
                sb_putc(&b, '~');
                sb_puts(&b, tmp + hl);
            } else {
                sb_puts(&b, tmp);
            }
            break;
        }
        case '$': sb_putc(&b, geteuid() == 0 ? '#' : '$'); break;
        case 'n': sb_putc(&b, '\n'); break;
        case 'e': sb_putc(&b, 27); break;
        case 's': sb_puts(&b, "sh"); break;
        case 'l': {                  /* the terminal's name: tty2 (bash: basename of ttyname) */
            static char lname[32];   /* the shell's terminal does not change: look it up once */
            if (!lname[0]) {
                const char *tn = ttyname(0), *base = tn ? strrchr(tn, '/') : 0;
                snprintf(lname, sizeof lname, "%s", base && base[1] ? base + 1 : "tty");
            }
            sb_puts(&b, lname);
            break;
        }
        case 'v': sb_puts(&b, "0.3"); break;
        case 'j': snprintf(tmp, sizeof tmp, "%d", jobs_count()); sb_puts(&b, tmp); break;
        case '!': snprintf(tmp, sizeof tmp, "%d", hist_total + 1); sb_puts(&b, tmp); break;
        case 't': {
            time_t t = time(0);
            struct tm tm;
            gmtime_r(&t, &tm);
            strftime(tmp, sizeof tmp, "%H:%M:%S", &tm);
            sb_puts(&b, tmp);
            break;
        }
        case '[': case ']': break;   /* bash's non-printing markers: not needed here */
        case '\\': sb_putc(&b, '\\'); break;
        default: sb_putc(&b, '\\'); sb_putc(&b, *s); break;
        }
    }
    return sb_take(&b);
}

/* ---- the editor -------------------------------------------------------------------------- */
struct line {
    char buf[LINE_MAX_LEN + 1];
    int len, cur;
    const char *prompt;
    int pw;          /* prompt width */
    int off;         /* first character shown (horizontal scrolling) */
};

static void refresh(struct line *l) {
    int cols = columns();
    int avail = cols - l->pw - 1;
    if (avail < 4) avail = 4;
    if (l->cur < l->off) l->off = l->cur;
    if (l->cur - l->off >= avail) l->off = l->cur - avail + 1;
    if (l->off > 0 && l->len - l->off < avail) {           /* show as much as fits */
        l->off = l->len - avail + 1;
        if (l->off < 0) l->off = 0;
        if (l->cur < l->off) l->off = l->cur;
    }
    int shown = l->len - l->off;
    if (shown > avail) shown = avail;
    struct strbuf b = { 0, 0, 0 };
    sb_putc(&b, '\r');
    /* only the last line of a multi-line prompt is redrawn */
    const char *p = strrchr(l->prompt, '\n');
    sb_puts(&b, p ? p + 1 : l->prompt);
    sb_putn(&b, l->buf + l->off, (size_t)shown);
    sb_puts(&b, "\x1b[K");
    int back = shown - (l->cur - l->off);
    if (back > 0) {
        char t[16];
        snprintf(t, sizeof t, "\x1b[%dD", back);
        sb_puts(&b, t);
    }
    out(b.s, b.len);
    free(b.s);
}

static void insert(struct line *l, const char *s, int n) {
    if (n > LINE_MAX_LEN - l->len) n = LINE_MAX_LEN - l->len;
    if (n <= 0) return;
    memmove(l->buf + l->cur + n, l->buf + l->cur, (size_t)(l->len - l->cur));
    memcpy(l->buf + l->cur, s, (size_t)n);
    l->len += n;
    l->cur += n;
    l->buf[l->len] = 0;
}

static void delete_range(struct line *l, int from, int to) {
    if (from >= to) return;
    memmove(l->buf + from, l->buf + to, (size_t)(l->len - to));
    l->len -= to - from;
    if (l->cur > to) l->cur -= to - from;
    else if (l->cur > from) l->cur = from;
    l->buf[l->len] = 0;
}

static int is_word_char(char c) { return c != ' ' && c != '\t' && c != '/' && c != ';' && c != '|' && c != '&'; }

static int word_left(struct line *l) {
    int i = l->cur;
    while (i > 0 && !is_word_char(l->buf[i - 1])) i--;
    while (i > 0 && is_word_char(l->buf[i - 1])) i--;
    return i;
}

static int word_right(struct line *l) {
    int i = l->cur;
    while (i < l->len && !is_word_char(l->buf[i])) i++;
    while (i < l->len && is_word_char(l->buf[i])) i++;
    return i;
}

/* ---- Tab completion ------------------------------------------------------------------------ */
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void add_candidate(const char *name, void *arg) {
    struct strvec *c = ((struct strvec **)arg)[0];
    const char *prefix = (const char *)((void **)arg)[1];
    if (!strncmp(name, prefix, strlen(prefix))) sv_push(c, xstrdup(name));
}

static int needs_escape(char c) { return strchr(" \t\\'\"$`&;|<>()*?[]#!{}", c) != 0; }

static void insert_escaped(struct line *l, const char *s) {
    for (; *s; s++) {
        if (needs_escape(*s)) insert(l, "\\", 1);
        insert(l, s, 1);
    }
}

static void complete(struct line *l) {
    /* the word being completed: back to an unescaped blank or operator */
    int ws = l->cur;
    while (ws > 0) {
        char c = l->buf[ws - 1];
        if (strchr(" \t;|&<>()", c) && !(ws >= 2 && l->buf[ws - 2] == '\\')) break;
        ws--;
    }
    char word[LINE_MAX_LEN + 1];
    int wl = 0;
    for (int i = ws; i < l->cur; i++) {
        if (l->buf[i] == '\\' && i + 1 < l->cur) i++;
        else if (l->buf[i] == '\'' || l->buf[i] == '"') continue;
        word[wl++] = l->buf[i];
    }
    word[wl] = 0;
    int k = ws;
    while (k > 0 && (l->buf[k - 1] == ' ' || l->buf[k - 1] == '\t')) k--;
    int cmdpos = k == 0 || strchr(";|&(", l->buf[k - 1]);
    if (!cmdpos) {
        /* after a keyword like "then" or "do" a command follows too */
        int s = k;
        while (s > 0 && l->buf[s - 1] != ' ' && l->buf[s - 1] != '\t' && !strchr(";|&(", l->buf[s - 1])) s--;
        static const char *const kw[] = { "then", "do", "else", "if", "while", "until", "!", "time", "exec", "command", "sudo", 0 };
        for (int i = 0; kw[i]; i++)
            if ((int)strlen(kw[i]) == k - s && !strncmp(l->buf + s, kw[i], (size_t)(k - s))) { cmdpos = 1; break; }
    }
    struct strvec c = { 0, 0, 0 };
    const char *prefix = word;      /* the part of the word the candidates start with */
    char dir[PATH_MAX];
    if (cmdpos && !strchr(word, '/')) {
        void *arg[2] = { &c, (void *)word };
        for (const struct builtin *b = builtins; b->name; b++) add_candidate(b->name, arg);
        func_list(add_candidate, arg);
        alias_list(add_candidate, arg);
        const char *path = var_get("PATH");
        if (!path) path = "/bin:/usr/bin:/sbin";
        char *pc = xstrdup(path), *save, *d;
        for (d = strtok_r(pc, ":", &save); d; d = strtok_r(0, ":", &save)) {
            DIR *dp = opendir(d);
            if (!dp) continue;
            struct dirent *e;
            while ((e = readdir(dp))) {
                if (e->d_name[0] == '.' || strncmp(e->d_name, word, (size_t)wl)) continue;
                char full[PATH_MAX];
                snprintf(full, sizeof full, "%s/%s", d, e->d_name);
                struct stat st;
                if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && access(full, X_OK) == 0)
                    sv_push(&c, xstrdup(e->d_name));
            }
            closedir(dp);
        }
        free(pc);
    } else {
        const char *slash = strrchr(word, '/');
        char lookup[PATH_MAX];
        if (slash) {
            snprintf(dir, sizeof dir, "%.*s", (int)(slash - word + 1), word);
            prefix = slash + 1;
        } else {
            strcpy(dir, "");
        }
        /* ~ and ~/x in the directory part */
        if (dir[0] == '~' && (dir[1] == '/' || !dir[1])) {
            const char *home = var_get("HOME");
            snprintf(lookup, sizeof lookup, "%s%s", home ? home : "", dir + 1);
        } else {
            snprintf(lookup, sizeof lookup, "%s", *dir ? dir : ".");
        }
        DIR *dp = opendir(lookup);
        if (dp) {
            struct dirent *e;
            size_t pl = strlen(prefix);
            while ((e = readdir(dp))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                if (e->d_name[0] == '.' && prefix[0] != '.') continue;
                if (strncmp(e->d_name, prefix, pl)) continue;
                char full[PATH_MAX * 2];
                snprintf(full, sizeof full, "%s/%s", lookup, e->d_name);
                struct stat st;
                int isdir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
                if (cmdpos && !isdir && access(full, X_OK) != 0) continue;
                size_t nl = strlen(e->d_name);
                char *s = xmalloc(nl + 2);
                memcpy(s, e->d_name, nl);
                if (isdir) s[nl++] = '/';
                s[nl] = 0;
                sv_push(&c, s);
            }
            closedir(dp);
        }
    }
    if (c.n > 1) {
        qsort(c.v, (size_t)c.n, sizeof *c.v, cmp_str);
        int u = 1;   /* remove duplicates (a builtin and a program of the same name) */
        for (int i = 1; i < c.n; i++) {
            if (strcmp(c.v[i], c.v[u - 1])) c.v[u++] = c.v[i];
            else free(c.v[i]);
        }
        c.n = u;
        c.v[u] = 0;
    }
    size_t pl = strlen(prefix);
    if (c.n == 0) {
        outs("\a");
    } else if (c.n == 1) {
        insert_escaped(l, c.v[0] + pl);
        size_t n = strlen(c.v[0]);
        if (!n || c.v[0][n - 1] != '/') insert(l, " ", 1);
    } else {
        size_t common = strlen(c.v[0]);
        for (int i = 1; i < c.n; i++) {
            size_t j = 0;
            while (j < common && c.v[i][j] == c.v[0][j]) j++;
            common = j;
        }
        if (common > pl) {
            char *add = xstrndup(c.v[0] + pl, common - pl);
            insert_escaped(l, add);
            free(add);
        } else {
            /* list the candidates in columns below the line, then redraw the prompt */
            int cols = columns(), w = 0;
            for (int i = 0; i < c.n; i++) { int n = (int)strlen(c.v[i]); if (n > w) w = n; }
            w += 2;
            int per = cols / w > 0 ? cols / w : 1;
            int rows = (c.n + per - 1) / per;
            struct strbuf b = { 0, 0, 0 };
            sb_puts(&b, "\r\n");
            if (c.n > 200) {
                char t[64];
                snprintf(t, sizeof t, "(%d possibilities; type more characters)\r\n", c.n);
                sb_puts(&b, t);
            } else {
                for (int r = 0; r < rows; r++) {
                    for (int col = 0; col < per; col++) {
                        int i = col * rows + r;
                        if (i >= c.n) break;
                        sb_puts(&b, c.v[i]);
                        if (col < per - 1 && (col + 1) * rows + r < c.n)
                            for (int s = (int)strlen(c.v[i]); s < w; s++) sb_putc(&b, ' ');
                    }
                    sb_puts(&b, "\r\n");
                }
            }
            /* reprint a multi-line prompt's leading lines too */
            const char *nl = strrchr(l->prompt, '\n');
            if (nl) sb_putn(&b, l->prompt, (size_t)(nl - l->prompt + 1));
            out(b.s, b.len);
            free(b.s);
        }
    }
    sv_free(&c);
}

/* ---- reading keys ---------------------------------------------------------------------------- */
enum { K_UP = 0x100, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DEL, K_WLEFT, K_WRIGHT, K_WDEL };

static int read_byte(void) {
    unsigned char c;
    for (;;) {
        ssize_t n = read(fd, &c, 1);
        if (n == 1) return c;
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
}

static int read_key(void) {
    int c = read_byte();
    if (c != 27) return c;
    int d = read_byte();
    if (d == 'b' || d == 'B') return K_WLEFT;     /* Alt+B */
    if (d == 'f' || d == 'F') return K_WRIGHT;    /* Alt+F */
    if (d == 'd') return K_WDEL;                  /* Alt+D */
    if (d == 127 || d == 8) return 23;            /* Alt+Backspace: like Ctrl+W */
    if (d != '[' && d != 'O') return 0;
    int e = read_byte();
    switch (e) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    }
    if (e >= '0' && e <= '9') {
        int n = e - '0', mod = 0, t;
        while ((t = read_byte()) >= '0' && t <= '9') n = n * 10 + (t - '0');
        if (t == ';') {                            /* ESC [ 1 ; 5 C  (Ctrl+arrow) */
            while ((t = read_byte()) >= '0' && t <= '9') mod = mod * 10 + (t - '0');
            if (t == 'C') return mod >= 3 ? K_WRIGHT : K_RIGHT;
            if (t == 'D') return mod >= 3 ? K_WLEFT : K_LEFT;
            if (t == 'H') return K_HOME;
            if (t == 'F') return K_END;
            return 0;
        }
        if (t != '~') return 0;
        if (n == 1 || n == 7) return K_HOME;
        if (n == 4 || n == 8) return K_END;
        if (n == 3) return K_DEL;
    }
    return 0;
}

char *le_readline(const char *prompt) {
    le_interrupted = 0;
    if (fd < 0 || raw_mode() < 0) return 0;
    struct line *l = xmalloc(sizeof *l);
    memset(l, 0, sizeof *l);
    l->prompt = prompt;
    const char *last = strrchr(prompt, '\n');
    l->pw = visible_width(last ? last + 1 : prompt);
    int hpos = hist_n;
    char *saved = 0;       /* the line being typed while browsing history */
    outs(prompt);
    char *result = 0;
    for (;;) {
        int k = read_key();
        if (k < 0) {                                   /* input closed */
            le_restore_terminal();
            free(saved);
            free(l);
            return 0;
        }
        switch (k) {
        case '\r': case '\n':
            l->cur = l->len;
            refresh(l);
            outs("\r\n");
            result = xstrdup(l->buf);
            goto done;
        case 3:                                         /* Ctrl+C */
            outs("^C\r\n");
            le_interrupted = 1;
            result = xstrdup("");
            goto done;
        case 4:                                         /* Ctrl+D */
            if (l->len == 0) {
                outs("\r\n");
                le_restore_terminal();
                free(saved);
                free(l);
                return 0;
            }
            /* fall through */
        case K_DEL:
            if (l->cur < l->len) delete_range(l, l->cur, l->cur + 1);
            break;
        case 127: case 8:                               /* Backspace */
            if (l->cur > 0) delete_range(l, l->cur - 1, l->cur);
            break;
        case 1: case K_HOME: l->cur = 0; break;         /* Ctrl+A */
        case 5: case K_END: l->cur = l->len; break;     /* Ctrl+E */
        case 2: case K_LEFT: if (l->cur > 0) l->cur--; break;
        case 6: case K_RIGHT: if (l->cur < l->len) l->cur++; break;
        case K_WLEFT: l->cur = word_left(l); break;
        case K_WRIGHT: l->cur = word_right(l); break;
        case K_WDEL: delete_range(l, l->cur, word_right(l)); break;
        case 21: delete_range(l, 0, l->cur); break;     /* Ctrl+U */
        case 11: delete_range(l, l->cur, l->len); break;/* Ctrl+K */
        case 23: delete_range(l, word_left(l), l->cur); break; /* Ctrl+W */
        case 12:                                        /* Ctrl+L */
            outs("\x1b[2J\x1b[H");
            if (last) out(prompt, (size_t)(last - prompt + 1));
            break;
        case 20:                                        /* Ctrl+T: swap characters */
            if (l->cur > 0 && l->len > 1) {
                int i = l->cur == l->len ? l->cur - 1 : l->cur;
                char t = l->buf[i - 1]; l->buf[i - 1] = l->buf[i]; l->buf[i] = t;
                l->cur = i + 1;
            }
            break;
        case '\t':
            complete(l);
            break;
        case K_UP: case 16: case K_DOWN: case 14: {    /* history; Ctrl+P / Ctrl+N */
            int up = k == K_UP || k == 16;
            int n = hpos + (up ? -1 : 1);
            if (n < 0 || n > hist_n) { outs("\a"); continue; }
            if (hpos == hist_n) { free(saved); saved = xstrdup(l->buf); }
            hpos = n;
            const char *src = hpos == hist_n ? (saved ? saved : "") : hist[hpos];
            l->len = (int)strnlen(src, LINE_MAX_LEN);
            memcpy(l->buf, src, (size_t)l->len);
            l->buf[l->len] = 0;
            l->cur = l->len;
            l->off = 0;
            break;
        }
        default:
            if (k < 32 || k > 255 || k == 127) continue;
            {
                char ch = (char)k;
                int at_end = l->cur == l->len && l->off == 0 && l->pw + l->len + 2 < columns();
                insert(l, &ch, 1);
                if (at_end) { out(&ch, 1); continue; }   /* typing at the end: just echo it */
            }
            break;
        }
        refresh(l);
    }
done:
    le_restore_terminal();
    free(saved);
    free(l);
    return result;
}
