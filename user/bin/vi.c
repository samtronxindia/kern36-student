/* vi - a small modal text editor in the style of vi/vim, written for kern36.
 *
 *   vi [FILE]
 *
 * Three modes, as in vi:
 *   NORMAL   keys are commands (move, delete, copy, paste, undo)
 *   INSERT   keys are text; Esc returns to NORMAL
 *   COMMAND  after ':' or '/', a line typed at the bottom of the screen
 *
 * NORMAL mode (a count may come first, e.g. 3dd, 10j, 42G):
 *   h j k l, arrows      move                0 ^ $          start / first text / end of line
 *   w b e                next / previous word, end of word
 *   gg G                 first / last line (NG: line N)
 *   Ctrl+F Ctrl+B        page down / up      Ctrl+D Ctrl+U  half a page
 *   i a I A o O          insert before / after cursor, at line start / end, new line below / above
 *   x X                  delete character under / before the cursor
 *   dd dw d$ D           delete line(s), word, to end of line
 *   cc cw C              change line, word, to end of line (delete, then INSERT)
 *   yy yw                copy line(s), word          p P    paste after / before
 *   r<c>                 replace one character       J      join the next line onto this one
 *   u  Ctrl+R            undo, redo                  .      (not supported)
 *   /text  n N           search forward, next match, previous match
 *   ZZ                   save and quit
 * COMMAND mode:
 *   :w [file]  :q  :q!  :wq  :x  :N (go to line N)  :set nu  :set nonu  :help
 *
 * Not vim: no visual mode, no registers, no regular expressions, no '.', no split windows.
 * The text is an array of lines; undo keeps whole-buffer snapshots, which is simple and fine
 * for the file sizes one edits on a teaching system. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

enum { K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DEL, K_PGUP, K_PGDN };
enum { NORMAL, INSERT };
#define TAB 8
#define UNDO_MAX 64
#define ESC 0x1b
#define CTRL(c) ((c) & 0x1f)

struct line { char *s; int len; };
struct snap { struct line *l; int n, cy, cx; };

static struct {
    struct line *l;      /* the text: always at least one line */
    int n;               /* number of lines */
    int cy, cx;          /* cursor: line index, byte index within the line */
    int top, left;       /* first line / first screen column shown */
    int rows, cols;      /* text area size (rows excludes the bottom line) */
    int mode, dirty, number;
    char file[256];
    char msg[160];
    char last_search[128];
    struct line *yank; int yank_n; int yank_lines;   /* yank_lines: whole lines vs. a piece */
    struct snap undo[UNDO_MAX], redo[UNDO_MAX];
    int nundo, nredo;
    struct termios orig;
    int raw;
} E;

/* ---- terminal --------------------------------------------------------------------------- */

static void out(const char *s) { size_t n = strlen(s); if (write(1, s, n) < 0) {} }

static void raw_off(void) {
    if (E.raw) { tcsetattr(0, TCSAFLUSH, &E.orig); E.raw = 0; }
}

static void die(const char *what) {
    out("\x1b[2J\x1b[H");
    raw_off();
    perror(what);
    exit(1);
}

static void raw_on(void) {
    if (tcgetattr(0, &E.orig) < 0) { fprintf(stderr, "vi: standard input is not a terminal\n"); exit(1); }
    atexit(raw_off);
    struct termios t = E.orig;
    t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_oflag &= ~(tcflag_t)OPOST;
    t.c_cflag |= CS8;
    t.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &t) < 0) die("vi: tcsetattr");
    E.raw = 1;
}

static int pushed_back = -1;   /* one byte read ahead that turned out not to belong to a key sequence */

static int read_byte(void) {
    unsigned char c;
    if (pushed_back >= 0) { int b = pushed_back; pushed_back = -1; return b; }
    for (;;) {
        ssize_t n = read(0, &c, 1);
        if (n == 1) return c;
        if (n == 0 || (n < 0 && errno == EIO)) return -1;     /* EOF, or the terminal hung up */
        if (errno != EINTR && errno != EAGAIN) die("vi: read");
    }
}

/* Is another byte already waiting? Lets a lone Esc be told apart from an arrow key, which
 * arrives as Esc [ A in one burst. */
static int more_input(int ms) {
    if (pushed_back >= 0) return 1;
    struct pollfd p = { 0, POLLIN, 0 };
    return poll(&p, 1, ms) > 0 && (p.revents & POLLIN);
}

static int read_key(void) {
    int c = read_byte();
    if (c != ESC || !more_input(40)) return c;
    int a = read_byte();
    if (a != '[' && a != 'O') { pushed_back = a; return ESC; }   /* Esc, then an ordinary key typed quickly */
    if (!more_input(40)) { pushed_back = a; return ESC; }
    int b = read_byte();
    if (b >= '0' && b <= '9') {
        int t = read_byte();
        if (t != '~') return ESC;
        switch (b) {
        case '1': case '7': return K_HOME;
        case '4': case '8': return K_END;
        case '3': return K_DEL;
        case '5': return K_PGUP;
        case '6': return K_PGDN;
        }
        return ESC;
    }
    switch (b) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    }
    return ESC;
}

static void window_size(void) {
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 10 && ws.ws_row > 2) {
        E.rows = ws.ws_row - 1;
        E.cols = ws.ws_col;
    } else {
        E.rows = 23;
        E.cols = 80;
    }
}

static void set_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(E.msg, sizeof E.msg, fmt, ap);
    va_end(ap);
}

/* ---- the text --------------------------------------------------------------------------- */

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("vi: out of memory");
    return p;
}

static struct line mkline(const char *s, int len) {
    struct line l;
    l.s = xmalloc((size_t)len + 1);
    memcpy(l.s, s, (size_t)len);
    l.s[len] = 0;
    l.len = len;
    return l;
}

static void insert_line(int at, const char *s, int len) {
    E.l = realloc(E.l, sizeof *E.l * (size_t)(E.n + 1));
    if (!E.l) die("vi: out of memory");
    memmove(&E.l[at + 1], &E.l[at], sizeof *E.l * (size_t)(E.n - at));
    E.l[at] = mkline(s, len);
    E.n++;
}

static void delete_line(int at) {
    free(E.l[at].s);
    memmove(&E.l[at], &E.l[at + 1], sizeof *E.l * (size_t)(E.n - at - 1));
    E.n--;
    if (E.n == 0) insert_line(0, "", 0);   /* the buffer is never empty */
}

static void line_insert(struct line *l, int at, const char *s, int len) {
    l->s = realloc(l->s, (size_t)(l->len + len) + 1);
    if (!l->s) die("vi: out of memory");
    memmove(l->s + at + len, l->s + at, (size_t)(l->len - at) + 1);
    memcpy(l->s + at, s, (size_t)len);
    l->len += len;
}

static void line_delete(struct line *l, int at, int len) {
    if (at + len > l->len) len = l->len - at;
    if (len <= 0) return;
    memmove(l->s + at, l->s + at + len, (size_t)(l->len - at - len) + 1);
    l->len -= len;
}

/* ---- undo: whole-buffer snapshots ------------------------------------------------------- */

static void snap_free(struct snap *s) {
    for (int i = 0; i < s->n; i++) free(s->l[i].s);
    free(s->l);
    s->l = 0;
    s->n = 0;
}

static struct snap snap_take(void) {
    struct snap s;
    s.l = xmalloc(sizeof *s.l * (size_t)E.n);
    for (int i = 0; i < E.n; i++) s.l[i] = mkline(E.l[i].s, E.l[i].len);
    s.n = E.n; s.cy = E.cy; s.cx = E.cx;
    return s;
}

static void snap_push(struct snap *stack, int *count, struct snap s) {
    if (*count == UNDO_MAX) {
        snap_free(&stack[0]);
        memmove(&stack[0], &stack[1], sizeof *stack * (UNDO_MAX - 1));
        (*count)--;
    }
    stack[(*count)++] = s;
}

/* Call BEFORE every change to the text. */
static void before_change(void) {
    snap_push(E.undo, &E.nundo, snap_take());
    while (E.nredo) snap_free(&E.redo[--E.nredo]);
    E.dirty = 1;
}

static void snap_restore(struct snap s) {
    for (int i = 0; i < E.n; i++) free(E.l[i].s);
    free(E.l);
    E.l = s.l; E.n = s.n; E.cy = s.cy; E.cx = s.cx;
}

static void undo(void) {
    if (!E.nundo) { set_msg("Already at oldest change"); return; }
    snap_push(E.redo, &E.nredo, snap_take());
    snap_restore(E.undo[--E.nundo]);
    E.dirty = 1;
}

static void redo(void) {
    if (!E.nredo) { set_msg("Already at newest change"); return; }
    snap_push(E.undo, &E.nundo, snap_take());
    snap_restore(E.redo[--E.nredo]);
    E.dirty = 1;
}

/* ---- files ------------------------------------------------------------------------------ */

static void open_file(const char *name) {
    snprintf(E.file, sizeof E.file, "%s", name);
    FILE *f = fopen(name, "r");
    if (!f) {
        if (errno == ENOENT) { set_msg("\"%s\" [New File]", name); return; }
        set_msg("\"%s\": %s", name, strerror(errno));
        return;
    }
    char *buf = 0;
    size_t cap = 0;
    ssize_t len;
    int count = 0;
    while ((len = getline(&buf, &cap, f)) >= 0) {
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) len--;
        insert_line(count++, buf, (int)len);
    }
    free(buf);
    fclose(f);
    if (count > 0) delete_line(E.n - 1);   /* drop the initial empty line */
    set_msg("\"%s\" %d lines", name, E.n);
}

static int save_file(const char *name) {
    if (name && *name) snprintf(E.file, sizeof E.file, "%s", name);
    if (!E.file[0]) { set_msg("No file name (use :w NAME)"); return -1; }
    FILE *f = fopen(E.file, "w");
    if (!f) { set_msg("\"%s\": %s", E.file, strerror(errno)); return -1; }
    long bytes = 0;
    for (int i = 0; i < E.n; i++) {
        if (fwrite(E.l[i].s, 1, (size_t)E.l[i].len, f) != (size_t)E.l[i].len || fputc('\n', f) == EOF) {
            set_msg("\"%s\": write error: %s", E.file, strerror(errno));
            fclose(f);
            return -1;
        }
        bytes += E.l[i].len + 1;
    }
    if (fclose(f) != 0) { set_msg("\"%s\": %s", E.file, strerror(errno)); return -1; }
    E.dirty = 0;
    set_msg("\"%s\" %d lines, %ld bytes written", E.file, E.n, bytes);
    return 0;
}

/* ---- screen ----------------------------------------------------------------------------- */

static int col_of(const struct line *l, int cx) {   /* screen column of byte cx (tabs expand) */
    int col = 0;
    for (int i = 0; i < cx && i < l->len; i++)
        col = l->s[i] == '\t' ? (col / TAB + 1) * TAB : col + 1;
    return col;
}

static int gutter(void) { return E.number ? 5 : 0; }

static void clamp_cursor(void) {
    if (E.cy < 0) E.cy = 0;
    if (E.cy >= E.n) E.cy = E.n - 1;
    int max = E.l[E.cy].len - (E.mode == NORMAL && E.l[E.cy].len > 0 ? 1 : 0);
    if (E.cx > max) E.cx = max;
    if (E.cx < 0) E.cx = 0;
}

static void refresh(void) {
    clamp_cursor();
    int width = E.cols - gutter();
    if (E.cy < E.top) E.top = E.cy;
    if (E.cy >= E.top + E.rows) E.top = E.cy - E.rows + 1;
    int ccol = col_of(&E.l[E.cy], E.cx);
    if (ccol < E.left) E.left = ccol;
    if (ccol >= E.left + width) E.left = ccol - width + 1;

    size_t cap = (size_t)(E.rows + 2) * (size_t)(E.cols + 16) + 64, n = 0;
    char *b = xmalloc(cap);
    n += (size_t)snprintf(b + n, cap - n, "\x1b[?25l\x1b[H");
    for (int y = 0; y < E.rows; y++) {
        int li = E.top + y;
        if (li >= E.n) {
            b[n++] = '~';
        } else {
            if (E.number) n += (size_t)snprintf(b + n, cap - n, "%4d ", li + 1);
            const struct line *l = &E.l[li];
            int col = 0;
            for (int i = 0; i < l->len && col < E.left + width; i++) {
                unsigned char c = (unsigned char)l->s[i];
                int w = c == '\t' ? (col / TAB + 1) * TAB - col : 1;
                for (int k = 0; k < w; k++, col++)
                    if (col >= E.left && col < E.left + width)
                        b[n++] = c == '\t' ? ' ' : (c < 32 || c == 127) ? '?' : (char)c;
            }
        }
        n += (size_t)snprintf(b + n, cap - n, "\x1b[K\r\n");
    }
    /* bottom line: message or mode on the left, position on the right */
    char left[200], right[40];
    if (E.msg[0]) snprintf(left, sizeof left, "%s", E.msg);
    else snprintf(left, sizeof left, "%s", E.mode == INSERT ? "-- INSERT --" : "");
    snprintf(right, sizeof right, "%d,%d %s", E.cy + 1, ccol + 1, E.dirty ? "[+]" : "   ");
    int room = E.cols - (int)strlen(right) - 1;
    if (room < 0) room = 0;
    n += (size_t)snprintf(b + n, cap - n, "%-*.*s%s\x1b[K", room, room, left, right);
    n += (size_t)snprintf(b + n, cap - n, "\x1b[%d;%dH\x1b[?25h", E.cy - E.top + 1,
                          ccol - E.left + gutter() + 1);
    if (write(1, b, n) < 0) {}
    free(b);
}

/* Read a line at the bottom of the screen (for ':' and '/'). Returns 0 if cancelled. */
static int prompt(char lead, char *buf, int cap) {
    int len = 0;
    buf[0] = 0;
    for (;;) {
        char line[300];
        snprintf(line, sizeof line, "\x1b[%d;1H%c%s\x1b[K", E.rows + 1, lead, buf);
        out(line);
        int k = read_key();
        if (k == ESC || k == CTRL('c')) return 0;
        if (k == '\r' || k == '\n') return 1;
        if (k == 127 || k == CTRL('h')) {
            if (len == 0) return 0;
            buf[--len] = 0;
        } else if (k >= 32 && k < 127 && len < cap - 1) {
            buf[len++] = (char)k;
            buf[len] = 0;
        }
    }
}

/* ---- movement --------------------------------------------------------------------------- */

static int is_word(int c) { return isalnum(c) || c == '_'; }

static void word_forward(void) {
    struct line *l = &E.l[E.cy];
    int x = E.cx;
    if (x < l->len) {
        int w = is_word((unsigned char)l->s[x]);
        if (!isspace((unsigned char)l->s[x]))
            while (x < l->len && !isspace((unsigned char)l->s[x]) && is_word((unsigned char)l->s[x]) == w) x++;
        while (x < l->len && isspace((unsigned char)l->s[x])) x++;
    }
    if (x >= l->len && E.cy + 1 < E.n) {   /* continue on the next line */
        E.cy++;
        l = &E.l[E.cy];
        x = 0;
        while (x < l->len && isspace((unsigned char)l->s[x])) x++;
    }
    E.cx = x;
}

static void word_backward(void) {
    struct line *l = &E.l[E.cy];
    int x = E.cx;
    if (x == 0) {
        if (E.cy == 0) return;
        E.cy--;
        l = &E.l[E.cy];
        x = l->len;
    }
    while (x > 0 && isspace((unsigned char)l->s[x - 1])) x--;
    if (x > 0) {
        int w = is_word((unsigned char)l->s[x - 1]);
        while (x > 0 && !isspace((unsigned char)l->s[x - 1]) && is_word((unsigned char)l->s[x - 1]) == w) x--;
    }
    E.cx = x;
}

static void word_end(void) {
    struct line *l = &E.l[E.cy];
    int x = E.cx + 1;
    while (x < l->len && isspace((unsigned char)l->s[x])) x++;
    if (x >= l->len) { if (l->len) E.cx = l->len - 1; return; }
    int w = is_word((unsigned char)l->s[x]);
    while (x + 1 < l->len && !isspace((unsigned char)l->s[x + 1]) && is_word((unsigned char)l->s[x + 1]) == w) x++;
    E.cx = x;
}

static void first_text(void) {
    struct line *l = &E.l[E.cy];
    E.cx = 0;
    while (E.cx < l->len && isspace((unsigned char)l->s[E.cx])) E.cx++;
}

static int search(const char *pat, int dir) {
    int plen = (int)strlen(pat);
    if (!plen) return 0;
    int y = E.cy, x = E.cx;
    for (int step = 0; step <= E.n; step++) {
        struct line *l = &E.l[y];
        if (dir > 0) {
            for (int i = (step == 0 ? x + 1 : 0); i + plen <= l->len; i++)
                if (!memcmp(l->s + i, pat, (size_t)plen)) { E.cy = y; E.cx = i; return 1; }
            y = (y + 1) % E.n;
        } else {
            for (int i = (step == 0 ? x - 1 : l->len - plen); i >= 0; i--)
                if (i + plen <= l->len && !memcmp(l->s + i, pat, (size_t)plen)) { E.cy = y; E.cx = i; return 1; }
            y = (y + E.n - 1) % E.n;
        }
    }
    set_msg("Pattern not found: %s", pat);
    return 0;
}

/* ---- yank and paste --------------------------------------------------------------------- */

static void yank_clear(void) {
    for (int i = 0; i < E.yank_n; i++) free(E.yank[i].s);
    free(E.yank);
    E.yank = 0;
    E.yank_n = 0;
}

static void yank_lines(int from, int count) {
    yank_clear();
    if (from + count > E.n) count = E.n - from;
    E.yank = xmalloc(sizeof *E.yank * (size_t)count);
    for (int i = 0; i < count; i++) E.yank[i] = mkline(E.l[from + i].s, E.l[from + i].len);
    E.yank_n = count;
    E.yank_lines = 1;
}

static void yank_piece(int y, int x, int len) {
    yank_clear();
    if (x + len > E.l[y].len) len = E.l[y].len - x;
    if (len < 0) len = 0;
    E.yank = xmalloc(sizeof *E.yank);
    E.yank[0] = mkline(E.l[y].s + x, len);
    E.yank_n = 1;
    E.yank_lines = 0;
}

static void paste(int after) {
    if (!E.yank_n) { set_msg("Nothing to paste"); return; }
    before_change();
    if (E.yank_lines) {
        int at = E.cy + (after ? 1 : 0);
        for (int i = 0; i < E.yank_n; i++) insert_line(at + i, E.yank[i].s, E.yank[i].len);
        E.cy = at;
        first_text();
    } else {
        int at = E.cx + (after && E.l[E.cy].len ? 1 : 0);
        line_insert(&E.l[E.cy], at, E.yank[0].s, E.yank[0].len);
        E.cx = at + E.yank[0].len - 1;
    }
}

/* ---- editing commands ------------------------------------------------------------------- */

static void delete_lines(int count) {
    before_change();
    if (E.cy + count > E.n) count = E.n - E.cy;
    yank_lines(E.cy, count);
    for (int i = 0; i < count; i++) delete_line(E.cy);
    if (E.cy >= E.n) E.cy = E.n - 1;
    first_text();
}

/* Number of bytes from the cursor to where `w` would move, staying on this line. */
static int word_span(int for_change) {
    int y = E.cy, x = E.cx;
    struct line *l = &E.l[y];
    if (for_change) {   /* cw stops at the end of the word, like vi */
        int e = x;
        if (e < l->len && !isspace((unsigned char)l->s[e])) {
            int w = is_word((unsigned char)l->s[e]);
            while (e < l->len && !isspace((unsigned char)l->s[e]) && is_word((unsigned char)l->s[e]) == w) e++;
        } else {
            while (e < l->len && isspace((unsigned char)l->s[e])) e++;
        }
        return e - x;
    }
    word_forward();
    int span = E.cy == y ? E.cx - x : l->len - x;
    E.cy = y; E.cx = x;
    return span;
}

static void delete_span(int len) {
    if (len > E.l[E.cy].len - E.cx) len = E.l[E.cy].len - E.cx;
    if (len <= 0) return;
    before_change();
    yank_piece(E.cy, E.cx, len);
    line_delete(&E.l[E.cy], E.cx, len);
}

static void join_line(void) {
    if (E.cy + 1 >= E.n) return;
    before_change();
    struct line *a = &E.l[E.cy], *b = &E.l[E.cy + 1];
    int skip = 0;
    while (skip < b->len && isspace((unsigned char)b->s[skip])) skip++;
    int at = a->len;
    if (a->len && b->len - skip > 0) line_insert(a, a->len, " ", 1);
    line_insert(a, a->len, b->s + skip, b->len - skip);
    delete_line(E.cy + 1);
    E.cx = at;
}

static void open_line(int below) {
    before_change();
    int at = E.cy + (below ? 1 : 0);
    /* copy the indentation of the current line */
    struct line *l = &E.l[E.cy];
    int ind = 0;
    while (ind < l->len && (l->s[ind] == ' ' || l->s[ind] == '\t')) ind++;
    char *copy = xmalloc((size_t)ind + 1);
    memcpy(copy, l->s, (size_t)ind);
    insert_line(at, copy, ind);
    free(copy);
    E.cy = at;
    E.cx = ind;
    E.mode = INSERT;
}

static void insert_key(int k) {
    struct line *l = &E.l[E.cy];
    if (k == '\r' || k == '\n') {
        int ind = 0;
        while (ind < E.cx && (l->s[ind] == ' ' || l->s[ind] == '\t')) ind++;
        char *rest = xmalloc((size_t)(ind + l->len - E.cx) + 1);
        memcpy(rest, l->s, (size_t)ind);
        memcpy(rest + ind, l->s + E.cx, (size_t)(l->len - E.cx));
        insert_line(E.cy + 1, rest, ind + l->len - E.cx);
        free(rest);
        l = &E.l[E.cy];
        l->len = E.cx;
        l->s[l->len] = 0;
        E.cy++;
        E.cx = ind;
    } else if (k == 127 || k == CTRL('h')) {
        if (E.cx > 0) {
            line_delete(l, E.cx - 1, 1);
            E.cx--;
        } else if (E.cy > 0) {
            int at = E.l[E.cy - 1].len;
            line_insert(&E.l[E.cy - 1], at, l->s, l->len);
            delete_line(E.cy);
            E.cy--;
            E.cx = at;
        }
    } else if (k == K_DEL) {
        line_delete(l, E.cx, 1);
    } else if (k == '\t' || (k >= 32 && k < 127)) {
        char c = (char)k;
        line_insert(l, E.cx, &c, 1);
        E.cx++;
    }
}

/* ---- ':' commands ----------------------------------------------------------------------- */

static void show_help(void) {
    static const char *help[] = {
        "kern36 vi - quick reference", "",
        "  move      h j k l or arrows   w b e words   0 ^ $ line   gg G file   Ctrl+F Ctrl+B pages",
        "  insert    i a I A o O         Esc returns to normal mode",
        "  delete    x X  dd  dw  D      a count repeats: 3dd deletes three lines",
        "  change    cc cw C  r<char>    J joins lines",
        "  copy      yy yw               p P paste after / before",
        "  undo      u                   Ctrl+R redo",
        "  search    /text  n  N",
        "  files     :w  :w NAME  :q  :q!  :wq  ZZ",
        "  other     :N go to line N     :set nu / :set nonu line numbers", "",
        "Press any key to continue",
    };
    out("\x1b[2J\x1b[H");
    for (unsigned i = 0; i < sizeof help / sizeof help[0]; i++) { out(help[i]); out("\r\n"); }
    read_key();
}

/* Returns 1 when the editor should exit. */
static int ex_command(char *cmd) {
    while (*cmd == ' ') cmd++;
    char *arg = cmd;
    while (*arg && *arg != ' ') arg++;
    if (*arg) { *arg++ = 0; while (*arg == ' ') arg++; }

    if (!*cmd) return 0;
    if (isdigit((unsigned char)*cmd)) {
        E.cy = atoi(cmd) - 1;
        clamp_cursor();
        first_text();
    } else if (!strcmp(cmd, "w")) {
        save_file(arg);
    } else if (!strcmp(cmd, "q")) {
        if (E.dirty) set_msg("No write since last change (:q! to discard, :wq to save)");
        else return 1;
    } else if (!strcmp(cmd, "q!")) {
        return 1;
    } else if (!strcmp(cmd, "wq") || !strcmp(cmd, "x")) {
        if (save_file(arg) == 0) return 1;
    } else if (!strcmp(cmd, "set")) {
        if (!strcmp(arg, "nu") || !strcmp(arg, "number")) E.number = 1;
        else if (!strcmp(arg, "nonu") || !strcmp(arg, "nonumber")) E.number = 0;
        else set_msg("Unknown option: %s", arg);
    } else if (!strcmp(cmd, "help") || !strcmp(cmd, "h")) {
        show_help();
    } else {
        set_msg("Not an editor command: %s", cmd);
    }
    return 0;
}

/* ---- NORMAL mode ------------------------------------------------------------------------ */

/* Returns 1 when the editor should exit. */
static int normal_key(int k) {
    static int count;          /* numeric prefix being typed */
    static int pending;        /* first key of a two-key command: d, c, y, g, Z */
    int n = count ? count : 1;
    struct line *l = &E.l[E.cy];

    if (pending) {
        int p = pending;
        pending = 0;
        int had = count;
        count = 0;
        if (p == 'g') { if (k == 'g') { E.cy = had ? had - 1 : 0; first_text(); } return 0; }
        if (p == 'Z') { if (k == 'Z') return ex_command((char[]){ 'x', 0 }); return 0; }
        if (p == 'r') {
            if (k >= 32 && k < 127 && l->len) { before_change(); E.l[E.cy].s[E.cx] = (char)k; }
            return 0;
        }
        if (k == p) {                                  /* dd, cc, yy */
            if (p == 'y') { yank_lines(E.cy, n); set_msg("%d line%s yanked", E.yank_n, E.yank_n == 1 ? "" : "s"); }
            else if (p == 'd') delete_lines(n);
            else {                                     /* cc: empty the line, keep it */
                before_change();
                yank_lines(E.cy, 1);
                E.l[E.cy].len = 0; E.l[E.cy].s[0] = 0; E.cx = 0;
                E.mode = INSERT;
            }
        } else if (k == 'w') {                         /* dw, cw, yw */
            int span = 0;
            for (int i = 0; i < n; i++) {
                int save = E.cx;
                E.cx += span;
                span += word_span(p == 'c');
                E.cx = save;
            }
            if (p == 'y') yank_piece(E.cy, E.cx, span);
            else { delete_span(span); if (p == 'c') { if (span <= 0) before_change(); E.mode = INSERT; } }
        } else if (k == '$') {                         /* d$, c$, y$ */
            if (p == 'y') yank_piece(E.cy, E.cx, l->len - E.cx);
            else {
                int span = l->len - E.cx;
                delete_span(span);
                if (p == 'c') { if (span <= 0) before_change(); E.mode = INSERT; }
            }
        }
        return 0;
    }

    if (k >= '0' && k <= '9' && (k != '0' || count)) { count = count * 10 + (k - '0'); return 0; }
    int had = count;
    count = 0;

    switch (k) {
    case 'h': case K_LEFT: case 127: E.cx -= n; break;
    case 'l': case K_RIGHT: case ' ': E.cx += n; break;
    case 'j': case K_DOWN: case '\r': E.cy += n; break;
    case 'k': case K_UP: E.cy -= n; break;
    case '0': case K_HOME: E.cx = 0; break;
    case '^': first_text(); break;
    case '$': case K_END: E.cx = l->len; break;
    case 'w': for (int i = 0; i < n; i++) word_forward(); break;
    case 'b': for (int i = 0; i < n; i++) word_backward(); break;
    case 'e': for (int i = 0; i < n; i++) word_end(); break;
    case 'G': E.cy = had ? had - 1 : E.n - 1; clamp_cursor(); first_text(); break;
    case CTRL('f'): case K_PGDN: E.cy += E.rows - 1; E.top += E.rows - 1; break;
    case CTRL('b'): case K_PGUP: E.cy -= E.rows - 1; E.top -= E.rows - 1; if (E.top < 0) E.top = 0; break;
    case CTRL('d'): E.cy += E.rows / 2; break;
    case CTRL('u'): E.cy -= E.rows / 2; break;
    case CTRL('l'): out("\x1b[2J"); break;
    case CTRL('g'):
        set_msg("\"%s\" %d lines%s", E.file[0] ? E.file : "[No Name]", E.n, E.dirty ? " [Modified]" : "");
        break;

    case 'i': before_change(); E.mode = INSERT; break;
    case 'a': before_change(); E.mode = INSERT; if (l->len) E.cx++; break;
    case 'I': before_change(); E.mode = INSERT; first_text(); break;
    case 'A': before_change(); E.mode = INSERT; E.cx = l->len; break;
    case 'o': open_line(1); break;
    case 'O': open_line(0); break;

    case 'x': case K_DEL: delete_span(n); break;
    case 'X':
        if (E.cx > 0) { if (n > E.cx) n = E.cx; E.cx -= n; delete_span(n); }
        break;
    case 'D': delete_span(l->len - E.cx); break;
    case 'C':
        if (l->len - E.cx > 0) delete_span(l->len - E.cx); else before_change();
        E.mode = INSERT;
        break;
    case 'J': for (int i = 0; i < n; i++) join_line(); break;
    case 'p': for (int i = 0; i < n; i++) paste(1); break;
    case 'P': for (int i = 0; i < n; i++) paste(0); break;
    case 'u': undo(); break;
    case CTRL('r'): redo(); break;

    case 'd': case 'c': case 'y': case 'g': case 'Z': case 'r':
        pending = k;
        count = had;      /* the count applies to the two-key command */
        break;

    case '/': {
        char buf[sizeof E.last_search];
        if (prompt('/', buf, sizeof buf) && buf[0]) {
            snprintf(E.last_search, sizeof E.last_search, "%s", buf);
            search(E.last_search, 1);
        }
        break;
    }
    case 'n': if (E.last_search[0]) search(E.last_search, 1); else set_msg("No previous search"); break;
    case 'N': if (E.last_search[0]) search(E.last_search, -1); else set_msg("No previous search"); break;

    case ':': {
        char buf[200];
        if (prompt(':', buf, sizeof buf)) return ex_command(buf);
        break;
    }
    case '.': set_msg("'.' (repeat) is not supported in this vi"); break;
    default: break;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && !strcmp(argv[1], "--help"))) {
        fprintf(stderr, "usage: vi [FILE]\n  a small vi-style editor; inside it, type :help\n");
        return 2;
    }
    insert_line(0, "", 0);
    if (argc == 2) open_file(argv[1]);
    else set_msg("kern36 vi - type :help for the keys, :q to quit");
    E.dirty = 0;
    raw_on();
    window_size();
    int eof = 0;
    for (;;) {
        refresh();
        int k = read_key();
        if (k < 0) { eof = 1; break; }    /* end of input (the terminal went away) */
        E.msg[0] = 0;
        if (E.mode == INSERT) {
            if (k == ESC || k == CTRL('c')) {
                E.mode = NORMAL;
                if (E.cx > 0) E.cx--;     /* vi steps back onto the last typed character */
            } else if (k == K_LEFT) E.cx--;
            else if (k == K_RIGHT) E.cx++;
            else if (k == K_UP) E.cy--;
            else if (k == K_DOWN) E.cy++;
            else if (k == K_HOME) E.cx = 0;
            else if (k == K_END) E.cx = E.l[E.cy].len;
            else insert_key(k);
        } else if (normal_key(k)) {
            break;
        }
    }
    out("\x1b[2J\x1b[H");
    raw_off();
    /* End of input never writes the file. With unsaved changes, say so and fail. */
    if (eof && E.dirty) {
        fprintf(stderr, "vi: end of input with unsaved changes; %s not saved\n", E.file[0] ? E.file : "the buffer");
        return 1;
    }
    return 0;
}
