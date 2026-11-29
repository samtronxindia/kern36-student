/* kilo - a small full-screen text editor (in the spirit of antirez's kilo; written from
 * scratch for kern36).
 *
 *   kilo [FILE]
 *
 * Keys: arrows, Home/End (Ctrl+A/E), PgUp/PgDn, Backspace/Delete, Enter, Tab;
 *       Ctrl+S save, Ctrl+Q quit (twice if there are unsaved changes), Ctrl+F find
 *       (Enter/arrows: next match, Esc: back), Ctrl+G go to line, Ctrl+K cut line,
 *       Ctrl+U paste the cut line, Ctrl+L redraw.
 *
 * How it works: the terminal is put in raw mode (termios), the file is an array of lines
 * (struct row) held in memory, and after every key the visible part of the file is
 * redrawn with ANSI escape sequences:  ESC[H (cursor home), ESC[K (erase to end of line),
 * ESC[row;colH (move the cursor), ESC[7m/ESC[m (reverse video for the status bar).
 * The whole screen is built in one buffer and written with a single write(2), so it
 * does not flicker. Tabs are shown as spaces up to the next multiple of 8. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <time.h>
#include <sys/ioctl.h>

#define TAB 8
#define QUIT_TIMES 2
#define CTRL(k) ((k) & 0x1f)

enum key { BACKSPACE = 127, ARROW_LEFT = 1000, ARROW_RIGHT, ARROW_UP, ARROW_DOWN, DEL_KEY, HOME_KEY,
           END_KEY, PAGE_UP, PAGE_DOWN };

struct row {
    char *chars;     /* the text (no newline) */
    int len;
    char *render;    /* as displayed (tabs expanded) */
    int rlen;
};

static struct {
    int cx, cy;          /* cursor: column in chars, row in the file */
    int rx;              /* cursor column on the screen (after tab expansion) */
    int rowoff, coloff;  /* scrolling */
    int screenrows, screencols;
    struct row *row;
    int numrows;
    int dirty;
    char *filename;
    char msg[120];
    time_t msg_time;
    struct termios orig;
    char *clip;          /* Ctrl+K / Ctrl+U clipboard: one line */
} E;

/* ---- terminal ---------------------------------------------------------------------------- */
static void die(const char *s) {
    if (write(1, "\x1b[2J\x1b[H", 7) < 0) {}
    tcsetattr(0, TCSAFLUSH, &E.orig);
    perror(s);
    exit(1);
}

static void raw_off(void) {
    tcsetattr(0, TCSAFLUSH, &E.orig);
}

static void raw_on(void) {
    if (tcgetattr(0, &E.orig) < 0) die("kilo: standard input is not a terminal");
    atexit(raw_off);
    struct termios t = E.orig;
    t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_oflag &= ~(tcflag_t)OPOST;
    t.c_cflag |= CS8;
    t.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &t) < 0) die("tcsetattr");
}

static int read_byte(void) {
    unsigned char c;
    for (;;) {
        ssize_t n = read(0, &c, 1);
        if (n == 1) return c;
        if (n < 0 && errno != EINTR && errno != EAGAIN) die("read");
        if (n == 0) return -1;
    }
}

static int read_key(void) {
    int c = read_byte();
    if (c != 0x1b) return c;
    int a = read_byte();
    if (a != '[' && a != 'O') return 0x1b;
    int b = read_byte();
    if (a == 'O') return b == 'H' ? HOME_KEY : b == 'F' ? END_KEY : 0x1b;
    if (b >= '0' && b <= '9') {
        int t = read_byte();
        if (t != '~') return 0x1b;
        switch (b) {
        case '1': case '7': return HOME_KEY;
        case '4': case '8': return END_KEY;
        case '3': return DEL_KEY;
        case '5': return PAGE_UP;
        case '6': return PAGE_DOWN;
        }
        return 0x1b;
    }
    switch (b) {
    case 'A': return ARROW_UP;
    case 'B': return ARROW_DOWN;
    case 'C': return ARROW_RIGHT;
    case 'D': return ARROW_LEFT;
    case 'H': return HOME_KEY;
    case 'F': return END_KEY;
    }
    return 0x1b;
}

static void window_size(void) {
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 2) {
        E.screenrows = ws.ws_row - 2;    /* status bar + message line */
        E.screencols = ws.ws_col;
    } else {
        E.screenrows = 22;
        E.screencols = 80;
    }
}

/* ---- rows ----------------------------------------------------------------------------------- */
static void render(struct row *r) {
    int tabs = 0;
    for (int i = 0; i < r->len; i++) if (r->chars[i] == '\t') tabs++;
    free(r->render);
    r->render = malloc((size_t)(r->len + tabs * (TAB - 1) + 1));
    if (!r->render) die("malloc");
    int k = 0;
    for (int i = 0; i < r->len; i++) {
        if (r->chars[i] == '\t') { r->render[k++] = ' '; while (k % TAB) r->render[k++] = ' '; }
        else r->render[k++] = (unsigned char)r->chars[i] < 32 ? '?' : r->chars[i];
    }
    r->render[k] = 0;
    r->rlen = k;
}

static int cx_to_rx(const struct row *r, int cx) {
    int rx = 0;
    for (int i = 0; i < cx && i < r->len; i++) rx = r->chars[i] == '\t' ? (rx + TAB) / TAB * TAB : rx + 1;
    return rx;
}

static void insert_row(int at, const char *s, size_t len) {
    if (at < 0 || at > E.numrows) return;
    E.row = realloc(E.row, sizeof *E.row * (size_t)(E.numrows + 1));
    if (!E.row) die("realloc");
    memmove(&E.row[at + 1], &E.row[at], sizeof *E.row * (size_t)(E.numrows - at));
    struct row *r = &E.row[at];
    r->chars = malloc(len + 1);
    if (!r->chars) die("malloc");
    memcpy(r->chars, s, len);
    r->chars[len] = 0;
    r->len = (int)len;
    r->render = 0;
    render(r);
    E.numrows++;
    E.dirty++;
}

static void delete_row(int at) {
    if (at < 0 || at >= E.numrows) return;
    free(E.row[at].chars);
    free(E.row[at].render);
    memmove(&E.row[at], &E.row[at + 1], sizeof *E.row * (size_t)(E.numrows - at - 1));
    E.numrows--;
    E.dirty++;
}

static void row_insert_char(struct row *r, int at, int c) {
    if (at < 0 || at > r->len) at = r->len;
    r->chars = realloc(r->chars, (size_t)r->len + 2);
    if (!r->chars) die("realloc");
    memmove(r->chars + at + 1, r->chars + at, (size_t)(r->len - at + 1));
    r->chars[at] = (char)c;
    r->len++;
    render(r);
    E.dirty++;
}

static void row_append(struct row *r, const char *s, size_t len) {
    r->chars = realloc(r->chars, (size_t)r->len + len + 1);
    if (!r->chars) die("realloc");
    memcpy(r->chars + r->len, s, len);
    r->len += (int)len;
    r->chars[r->len] = 0;
    render(r);
    E.dirty++;
}

static void row_delete_char(struct row *r, int at) {
    if (at < 0 || at >= r->len) return;
    memmove(r->chars + at, r->chars + at + 1, (size_t)(r->len - at));
    r->len--;
    render(r);
    E.dirty++;
}

/* ---- editing --------------------------------------------------------------------------------- */
static void insert_char(int c) {
    if (E.cy == E.numrows) insert_row(E.numrows, "", 0);
    row_insert_char(&E.row[E.cy], E.cx, c);
    E.cx++;
}

static void insert_newline(void) {
    if (E.cx == 0) insert_row(E.cy, "", 0);
    else {
        struct row *r = &E.row[E.cy];
        insert_row(E.cy + 1, r->chars + E.cx, (size_t)(r->len - E.cx));
        r = &E.row[E.cy];
        r->len = E.cx;
        r->chars[r->len] = 0;
        render(r);
    }
    E.cy++;
    E.cx = 0;
}

static void delete_char(void) {
    if (E.cy == E.numrows || (E.cx == 0 && E.cy == 0)) return;
    struct row *r = &E.row[E.cy];
    if (E.cx > 0) {
        row_delete_char(r, E.cx - 1);
        E.cx--;
    } else {
        E.cx = E.row[E.cy - 1].len;
        row_append(&E.row[E.cy - 1], r->chars, (size_t)r->len);
        delete_row(E.cy);
        E.cy--;
    }
}

/* ---- files ------------------------------------------------------------------------------------ */
static void set_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(E.msg, sizeof E.msg, fmt, ap);
    va_end(ap);
    E.msg_time = time(0);
}

static void open_file(const char *name) {
    free(E.filename);
    E.filename = strdup(name);
    FILE *f = fopen(name, "r");
    if (!f) {
        if (errno != ENOENT) die(name);
        set_msg("new file");
        return;
    }
    char *line = 0;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) != -1) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
        insert_row(E.numrows, line, (size_t)n);
    }
    free(line);
    fclose(f);
    E.dirty = 0;
}

static char *prompt(const char *fmt, void (*callback)(char *, int));

static void save(void) {
    if (!E.filename) {
        E.filename = prompt("Save as: %s (Esc to cancel)", 0);
        if (!E.filename) { set_msg("save cancelled"); return; }
    }
    size_t total = 0;
    for (int i = 0; i < E.numrows; i++) total += (size_t)E.row[i].len + 1;
    char *buf = malloc(total ? total : 1), *p = buf;
    if (!buf) die("malloc");
    for (int i = 0; i < E.numrows; i++) {
        memcpy(p, E.row[i].chars, (size_t)E.row[i].len);
        p += E.row[i].len;
        *p++ = '\n';
    }
    int fd = open(E.filename, O_RDWR | O_CREAT, 0644);
    int ok = fd >= 0 && ftruncate(fd, (off_t)total) == 0;
    size_t done = 0;
    while (ok && done < total) {
        ssize_t w = write(fd, buf + done, total - done);
        if (w < 0) { if (errno == EINTR) continue; ok = 0; break; }
        done += (size_t)w;
    }
    if (fd >= 0 && close(fd) < 0) ok = 0;
    free(buf);
    if (ok) { E.dirty = 0; set_msg("%zu bytes written to %s", total, E.filename); }
    else set_msg("cannot save: %s", strerror(errno));
}

/* ---- find --------------------------------------------------------------------------------- */
static void find_callback(char *query, int key) {
    static int last = -1, dir = 1;
    if (key == '\r' || key == 0x1b) { last = -1; dir = 1; return; }
    if (key == ARROW_RIGHT || key == ARROW_DOWN) dir = 1;
    else if (key == ARROW_LEFT || key == ARROW_UP) dir = -1;
    else { last = -1; dir = 1; }
    if (last == -1) dir = 1;
    int cur = last;
    for (int i = 0; i < E.numrows; i++) {
        cur += dir;
        if (cur == -1) cur = E.numrows - 1;
        else if (cur == E.numrows) cur = 0;
        char *m = strstr(E.row[cur].chars, query);
        if (m) {
            last = cur;
            E.cy = cur;
            E.cx = (int)(m - E.row[cur].chars);
            E.rowoff = E.numrows;   /* scroll so the match is at the top */
            break;
        }
    }
}

static void find(void) {
    int cx = E.cx, cy = E.cy, co = E.coloff, ro = E.rowoff;
    char *q = prompt("Search: %s (arrows: next/previous, Enter: stay, Esc: cancel)", find_callback);
    if (q) free(q);
    else { E.cx = cx; E.cy = cy; E.coloff = co; E.rowoff = ro; }
}

/* ---- output -------------------------------------------------------------------------------- */
struct abuf { char *b; size_t len; };

static void ab_add(struct abuf *ab, const char *s, size_t n) {
    char *nb = realloc(ab->b, ab->len + n);
    if (!nb) die("realloc");
    memcpy(nb + ab->len, s, n);
    ab->b = nb;
    ab->len += n;
}
static void ab_str(struct abuf *ab, const char *s) { ab_add(ab, s, strlen(s)); }

static void scroll(void) {
    E.rx = E.cy < E.numrows ? cx_to_rx(&E.row[E.cy], E.cx) : 0;
    if (E.cy < E.rowoff) E.rowoff = E.cy;
    if (E.cy >= E.rowoff + E.screenrows) E.rowoff = E.cy - E.screenrows + 1;
    if (E.rx < E.coloff) E.coloff = E.rx;
    if (E.rx >= E.coloff + E.screencols) E.coloff = E.rx - E.screencols + 1;
}

static void refresh(void) {
    scroll();
    struct abuf ab = { 0, 0 };
    ab_str(&ab, "\x1b[H");
    for (int y = 0; y < E.screenrows; y++) {
        int fr = y + E.rowoff;
        if (fr >= E.numrows) {
            if (E.numrows == 0 && y == E.screenrows / 3) {
                char w[80];
                int n = snprintf(w, sizeof w, "kilo editor -- Ctrl+S save, Ctrl+Q quit, Ctrl+F find");
                if (n > E.screencols) n = E.screencols;
                int pad = (E.screencols - n) / 2;
                if (pad) { ab_str(&ab, "~"); pad--; }
                while (pad-- > 0) ab_str(&ab, " ");
                ab_add(&ab, w, (size_t)n);
            } else {
                ab_str(&ab, "~");
            }
        } else {
            int len = E.row[fr].rlen - E.coloff;
            if (len < 0) len = 0;
            if (len > E.screencols) len = E.screencols;
            ab_add(&ab, E.row[fr].render + E.coloff, (size_t)len);
        }
        ab_str(&ab, "\x1b[K\r\n");
    }
    /* status bar */
    char st[200], rst[80];
    int len = snprintf(st, sizeof st, " %.40s%s - %d lines", E.filename ? E.filename : "[no name]",
                       E.dirty ? " (modified)" : "", E.numrows);
    int rlen = snprintf(rst, sizeof rst, "%d:%d ", E.cy + 1, E.cx + 1);
    if (len > E.screencols) len = E.screencols;
    ab_str(&ab, "\x1b[7m");
    ab_add(&ab, st, (size_t)len);
    while (len < E.screencols) {
        if (E.screencols - len == rlen) { ab_add(&ab, rst, (size_t)rlen); break; }
        ab_str(&ab, " ");
        len++;
    }
    ab_str(&ab, "\x1b[m\r\n\x1b[K");
    int ml = (int)strlen(E.msg);
    if (ml > E.screencols) ml = E.screencols;
    if (ml && time(0) - E.msg_time < 5) ab_add(&ab, E.msg, (size_t)ml);
    char pos[32];
    snprintf(pos, sizeof pos, "\x1b[%d;%dH", E.cy - E.rowoff + 1, E.rx - E.coloff + 1);
    ab_str(&ab, pos);
    size_t off = 0;
    while (off < ab.len) {
        ssize_t w = write(1, ab.b + off, ab.len - off);
        if (w < 0) { if (errno == EINTR) continue; break; }
        off += (size_t)w;
    }
    free(ab.b);
}

/* Read a line in the message bar; callback (if any) sees the text after every key. */
static char *prompt(const char *fmt, void (*callback)(char *, int)) {
    size_t cap = 128, len = 0;
    char *buf = malloc(cap);
    if (!buf) die("malloc");
    buf[0] = 0;
    for (;;) {
        set_msg(fmt, buf);
        refresh();
        int c = read_key();
        if (c == DEL_KEY || c == CTRL('h') || c == BACKSPACE) { if (len) buf[--len] = 0; }
        else if (c == 0x1b || c == -1) {
            set_msg("%s", "");
            if (callback) callback(buf, c);
            free(buf);
            return 0;
        } else if (c == '\r') {
            if (len) {
                set_msg("%s", "");
                if (callback) callback(buf, c);
                return buf;
            }
        } else if (c >= 32 && c < 127) {
            if (len + 1 == cap) { cap *= 2; buf = realloc(buf, cap); if (!buf) die("realloc"); }
            buf[len++] = (char)c;
            buf[len] = 0;
        }
        if (callback) callback(buf, c);
    }
}

static void move(int key) {
    struct row *r = E.cy < E.numrows ? &E.row[E.cy] : 0;
    switch (key) {
    case ARROW_LEFT:
        if (E.cx > 0) E.cx--;
        else if (E.cy > 0) { E.cy--; E.cx = E.row[E.cy].len; }
        break;
    case ARROW_RIGHT:
        if (r && E.cx < r->len) E.cx++;
        else if (r && E.cx == r->len) { E.cy++; E.cx = 0; }
        break;
    case ARROW_UP: if (E.cy > 0) E.cy--; break;
    case ARROW_DOWN: if (E.cy < E.numrows) E.cy++; break;
    }
    r = E.cy < E.numrows ? &E.row[E.cy] : 0;
    int rl = r ? r->len : 0;
    if (E.cx > rl) E.cx = rl;
}

static int process_key(void) {
    static int quit_times = QUIT_TIMES;
    int c = read_key();
    switch (c) {
    case -1:
        return 0;
    case '\r':
        insert_newline();
        break;
    case CTRL('q'):
        if (E.dirty && --quit_times > 0) {
            set_msg("unsaved changes: press Ctrl+Q again to quit without saving, Ctrl+S to save");
            return 1;
        }
        return 0;
    case CTRL('s'): save(); break;
    case CTRL('f'): find(); break;
    case CTRL('l'): break;
    case CTRL('g'): {
        char *s = prompt("Go to line: %s", 0);
        if (s) {
            int n = atoi(s);
            if (n >= 1) { E.cy = n - 1 < E.numrows ? n - 1 : E.numrows; E.cx = 0; }
            free(s);
        }
        break;
    }
    case CTRL('k'):
        if (E.cy < E.numrows) {
            free(E.clip);
            E.clip = strdup(E.row[E.cy].chars);
            delete_row(E.cy);
            E.cx = 0;
        }
        break;
    case CTRL('u'):
        if (E.clip) { insert_row(E.cy, E.clip, strlen(E.clip)); E.cy++; E.cx = 0; }
        break;
    case HOME_KEY: case CTRL('a'): E.cx = 0; break;
    case END_KEY: case CTRL('e'): if (E.cy < E.numrows) E.cx = E.row[E.cy].len; break;
    case BACKSPACE: case CTRL('h'): delete_char(); break;
    case DEL_KEY: move(ARROW_RIGHT); delete_char(); break;
    case PAGE_UP: case PAGE_DOWN: {
        if (c == PAGE_UP) E.cy = E.rowoff;
        else { E.cy = E.rowoff + E.screenrows - 1; if (E.cy > E.numrows) E.cy = E.numrows; }
        for (int i = 0; i < E.screenrows; i++) move(c == PAGE_UP ? ARROW_UP : ARROW_DOWN);
        break;
    }
    case ARROW_UP: case ARROW_DOWN: case ARROW_LEFT: case ARROW_RIGHT: move(c); break;
    case 0x1b: break;
    default:
        if (c == '\t' || (c >= 32 && c < 256 && c != 127)) insert_char(c);
        break;
    }
    quit_times = QUIT_TIMES;
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 2) { fprintf(stderr, "usage: kilo [FILE]\n"); return 1; }
    if (!isatty(0) || !isatty(1)) { fprintf(stderr, "kilo: needs a terminal\n"); return 1; }
    raw_on();
    window_size();
    if (argc == 2) open_file(argv[1]);
    set_msg("Ctrl+S save | Ctrl+Q quit | Ctrl+F find | Ctrl+G go to line | Ctrl+K/Ctrl+U cut/paste line");
    do {
        window_size();
        refresh();
    } while (process_key());
    if (write(1, "\x1b[2J\x1b[H", 7) < 0) {}
    return 0;
}
