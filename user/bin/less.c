/* less - a pager that can move backward as well as forward.
 *   less [-N] [-i] [-F] [-R] [-X] [FILE...]
 * Reads the files (or standard input) a line at a time, only as far as the screen needs,
 * and keeps the lines in memory so it can go back. Long lines wrap onto the next screen
 * row; tabs go to multiples of 8; ANSI colour/bold sequences (ESC [ ... m, which man uses
 * for headings) are passed to the terminal; other control characters are shown as ^X.
 * When standard output is not a terminal it copies its input, like cat. Keys are read from
 * the terminal: standard input if the text comes from files, otherwise standard error or
 * /dev/tty, so "ls -l | less" works. Options are also taken from $LESS (e.g. LESS=Ni).
 *
 * Keys (N = an optional count typed first):
 *   q Q ZZ Ctrl+C  quit            j Enter Down e Ctrl+N  N lines down
 *   k y Up Ctrl+P  N lines up      space f z PageDown Ctrl+F  a screen down
 *   b w PageUp Ctrl+B  a screen up  d Ctrl+D / u Ctrl+U  half a screen down / up
 *   g Home <  first line (or line N)      G End >  last line (or line N)
 *   /RE  search forward for a regular expression (grep -E syntax)   ?RE  search backward
 *   n  repeat the search    N  repeat it in the other direction    -N  toggle line numbers
 *   :n :p  next / previous file    Ctrl+L r  redraw    h H  this help
 * Searches start at the second line on the screen and show the matching line at the top. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <termios.h>
#include <err.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include "util.h"
#include "regex.h"

#define ESC 0x1b
#define CTRL(c) ((c) & 0x1f)
enum { K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_PGUP, K_PGDN, K_HOME, K_END };

static int opt_num, opt_icase, opt_quit_one, opt_dummy;
static int tty = -1, raw;
static struct termios saved;
static int rows = 24, cols = 80;

/* ---- the text: lines read on demand ---- */
static char **files;
static int nfiles, cur_file;
static FILE *in;
static const char *in_name;
static char **line;
static size_t *len, nlines, lcap;
static int at_eof;
static long long in_size;   /* bytes, if a regular file; else -1 */

static int ensure(size_t want) {   /* read until line `want` exists; 1 if it does */
    while (nlines <= want && !at_eof) {
        char *s = NULL;
        size_t cap = 0;
        ssize_t n = in ? getline(&s, &cap, in) : -1;
        if (n <= 0) { free(s); at_eof = 1; break; }
        if (s[n - 1] == '\n') s[--n] = 0;
        if (n && s[n - 1] == '\r') s[--n] = 0;
        if (nlines == lcap) {
            lcap = lcap ? lcap * 2 : 1024;
            line = xrealloc(line, lcap * sizeof *line);
            len = xrealloc(len, lcap * sizeof *len);
        }
        line[nlines] = s;
        len[nlines++] = (size_t)n;
    }
    return nlines > want;
}

static void close_input(void) {
    for (size_t i = 0; i < nlines; i++) free(line[i]);
    nlines = 0;
    at_eof = 0;
    if (in && in != stdin) fclose(in);
    in = NULL;
}

static int open_input_file(int k) {
    close_input();
    cur_file = k;
    in_name = nfiles ? files[k] : NULL;
    in_size = -1;
    if (!in_name || !strcmp(in_name, "-")) { in = stdin; in_name = nfiles ? "-" : NULL; }
    else if (!(in = fopen(in_name, "r"))) return -1;
    struct stat st;
    if (fstat(fileno(in), &st) == 0) {
        if (S_ISDIR(st.st_mode)) { fclose(in); in = NULL; errno = EISDIR; return -1; }
        if (S_ISREG(st.st_mode)) in_size = st.st_size;
    }
    return 0;
}

/* ---- the terminal ---- */
static void restore(void) {
    if (raw) {
        char b[32];
        int n = snprintf(b, sizeof b, "\x1b[0m\x1b[%d;1H\x1b[K", rows);
        write_all(1, b, (size_t)n);
        tcsetattr(tty, TCSADRAIN, &saved);
    }
    raw = 0;
}

static void on_signal(int sig) {
    restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void set_raw(void) {
    struct termios t = saved;
    cfmakeraw(&t);
    t.c_oflag |= OPOST;
    if (tcsetattr(tty, TCSADRAIN, &t) == 0) raw = 1;
}

static void get_size(void) {
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 2 && ws.ws_col > 10) { rows = ws.ws_row; cols = ws.ws_col; }
}

static int pending(int ms) {
    struct pollfd p = { tty, POLLIN, 0 };
    return poll(&p, 1, ms) > 0 && (p.revents & POLLIN);
}

static int rd(void) {
    unsigned char c;
    for (;;) {
        ssize_t n = read(tty, &c, 1);
        if (n == 1) return c;
        if (n < 0 && errno == EINTR) continue;
        return 'q';
    }
}

static int getkey(void) {
    int c = rd();
    if (c != ESC || !pending(50)) return c;
    int a = rd();
    if (a != '[' && a != 'O') return a;
    int b = rd();
    if (b >= '0' && b <= '9') {
        int t = rd();
        while (t >= '0' && t <= '9') t = rd();
        if (t != '~') return ESC;
        switch (b) {
        case '1': case '7': return K_HOME;
        case '4': case '8': return K_END;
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

/* ---- layout: how a line is cut into screen rows ---- */
static int numw(void) { return opt_num ? 8 : 0; }
static int textw(void) { int w = cols - numw(); return w < 8 ? 8 : w; }

/* Width of the character at s[i] when it starts at column col; *adv = bytes it uses. */
static int char_width(const char *s, size_t n, size_t i, int col, size_t *adv) {
    unsigned char c = (unsigned char)s[i];
    *adv = 1;
    if (c == ESC && i + 1 < n && s[i + 1] == '[') {          /* CSI: zero width */
        size_t k = i + 2;
        while (k < n && !(s[k] >= 0x40 && s[k] <= 0x7e)) k++;
        *adv = k < n ? k - i + 1 : n - i;
        return 0;
    }
    if (c == '\t') return 8 - col % 8;
    if (c < 32 || c == 127) return 2;                          /* ^X */
    if (c >= 0x80) {                                           /* UTF-8: one column per character */
        size_t k = i + 1;
        while (k < n && ((unsigned char)s[k] & 0xc0) == 0x80) k++;
        *adv = k - i;
        return 1;
    }
    return 1;
}

static int line_rows(size_t li) {
    const char *s = line[li];
    size_t n = len[li], adv;
    int col = 0, r = 1, w = textw();
    for (size_t i = 0; i < n; i += adv) {
        int cw = char_width(s, n, i, col, &adv);
        if (cw && col + cw > w) { r++; col = 0; if (s[i] == '\t') cw = 8; }
        col += cw;
    }
    return r;
}

/* Append to the output buffer. */
static char *ob;
static size_t obn, obcap;
static void put(const char *s, size_t n) {
    if (obn + n > obcap) { obcap = (obn + n) * 2 + 4096; ob = xrealloc(ob, obcap); }
    memcpy(ob + obn, s, n);
    obn += n;
}
static void puts_(const char *s) { put(s, strlen(s)); }

/* Emit screen row `sub` of line li (escape sequences of earlier rows are replayed so bold
 * text that wraps stays bold). */
static void render_row(size_t li, int sub) {
    const char *s = line[li];
    size_t n = len[li], adv;
    int col = 0, r = 0, w = textw();
    if (opt_num) {
        char b[16];
        if (sub == 0) snprintf(b, sizeof b, "%7zu ", li + 1);
        else snprintf(b, sizeof b, "%8s", "");
        put(b, strlen(b));
    }
    for (size_t i = 0; i < n; i += adv) {
        int cw = char_width(s, n, i, col, &adv);
        if (cw && col + cw > w) {
            if (r == sub) return;
            r++;
            col = 0;
            if (s[i] == '\t') cw = 8;
        }
        if (cw == 0) {                     /* an escape sequence: SGR (…m) only */
            if (adv > 2 && s[i + adv - 1] == 'm') put(s + i, adv);
            continue;
        }
        if (r == sub) {
            unsigned char c = (unsigned char)s[i];
            if (c == '\t') { for (int k = 0; k < cw; k++) put(" ", 1); }
            else if (c < 32 || c == 127) { char b[2] = { '^', (char)(c == 127 ? '?' : c + 64) }; put(b, 2); }
            else put(s + i, adv);
        }
        col += cw;
    }
}

/* ---- position ---- */
static size_t top_line;
static int top_sub;
static char msg[160];

static int text_rows(void) { return rows - 1; }

/* Is there anything below the screen when it starts at (l, s)? */
static int more_below(size_t l, int s) {
    int left = text_rows();
    while (left > 0) {
        if (!ensure(l)) return 0;
        int r = line_rows(l) - s;
        if (r > left) return 1;
        left -= r;
        l++;
        s = 0;
    }
    return ensure(l);
}

static void down(long n) {
    while (n-- > 0 && more_below(top_line, top_sub)) {
        if (top_sub + 1 < line_rows(top_line)) top_sub++;
        else { top_line++; top_sub = 0; }
    }
}

static void up(long n) {
    while (n-- > 0) {
        if (top_sub > 0) top_sub--;
        else if (top_line > 0) { top_line--; top_sub = line_rows(top_line) - 1; }
        else break;
    }
}

static void goto_end(void) {
    ensure((size_t)-2);
    if (!nlines) { top_line = 0; top_sub = 0; return; }
    top_line = nlines - 1;
    top_sub = line_rows(top_line) - 1;
    up(text_rows() - 1);
}

static void goto_line(size_t l) {
    ensure(l);
    top_line = l < nlines ? l : nlines ? nlines - 1 : 0;
    top_sub = 0;
    if (!more_below(top_line, 0)) goto_end();   /* keep the screen full near the end */
}

static void draw(void) {
    get_size();
    obn = 0;
    puts_("\x1b[?25l");
    size_t l = top_line;
    int s = top_sub, last = -1;
    for (int r = 0; r < text_rows(); r++) {
        char b[24];
        snprintf(b, sizeof b, "\x1b[%d;1H", r + 1);
        puts_(b);
        if (ensure(l)) {
            render_row(l, s);
            last = (int)l;
            if (++s >= line_rows(l)) { l++; s = 0; }
        } else {
            puts_("~");
        }
        puts_("\x1b[0m\x1b[K");
    }
    char b[256];
    snprintf(b, sizeof b, "\x1b[%d;1H\x1b[7m", rows);
    puts_(b);
    if (msg[0]) {
        snprintf(b, sizeof b, "%s", msg);
        msg[0] = 0;
    } else {
        int end = !more_below(top_line, top_sub);
        int k = snprintf(b, sizeof b, "%s%s", in_name ? in_name : "", in_name ? " " : "");
        if (nfiles > 1) k += snprintf(b + k, sizeof b - (size_t)k, "(file %d of %d) ", cur_file + 1, nfiles);
        if (last >= 0) k += snprintf(b + k, sizeof b - (size_t)k, "lines %zu-%d", top_line + 1, last + 1);
        if (at_eof) k += snprintf(b + k, sizeof b - (size_t)k, "/%zu", nlines);
        if (end) snprintf(b + k, sizeof b - (size_t)k, " (END)");
        else if (in_size > 0 && last >= 0) {
            long long done = 0;   /* bytes up to the last line shown (when known) */
            for (int i = 0; i <= last; i++) done += (long long)len[i] + 1;
            snprintf(b + k, sizeof b - (size_t)k, " %lld%%", done * 100 / in_size > 100 ? 100 : done * 100 / in_size);
        }
    }
    b[cols - 1 < (int)sizeof b - 1 ? cols - 1 : (int)sizeof b - 1] = 0;
    puts_(b);
    puts_("\x1b[0m\x1b[K\x1b[?25h");
    write_all(1, ob, obn);
}

/* ---- searching ---- */
static struct re *pat;
static int pat_dir = 1;

static int line_matches(size_t l) {
    /* match against the text without escape sequences */
    static char *buf;
    static size_t cap;
    if (len[l] + 1 > cap) { cap = len[l] * 2 + 64; buf = xrealloc(buf, cap); }
    size_t k = 0, adv;
    for (size_t i = 0; i < len[l]; i += adv) {
        int w = char_width(line[l], len[l], i, 0, &adv);
        if (w || line[l][i] != ESC) { memcpy(buf + k, line[l] + i, adv); k += adv; }
    }
    return re_match_any(pat, buf, k);
}

static void search(int dir) {
    if (!pat) { snprintf(msg, sizeof msg, "No previous regular expression"); return; }
    size_t l = top_line;
    for (;;) {
        if (dir > 0) { l++; if (!ensure(l)) break; }
        else { if (l == 0) break; l--; }
        if (line_matches(l)) { top_line = l; top_sub = 0; return; }
    }
    snprintf(msg, sizeof msg, "Pattern not found");
}

/* Read a line of input on the prompt row; returns 0 if cancelled. */
static int prompt(const char *p, char *out, size_t cap) {
    size_t n = 0;
    for (;;) {
        char b[300];
        int k = snprintf(b, sizeof b, "\x1b[%d;1H\x1b[K%s%.*s", rows, p, (int)n, out);
        write_all(1, b, (size_t)k);
        int c = getkey();
        if (c == '\r' || c == '\n') { out[n] = 0; return 1; }
        if (c == ESC || c == CTRL('c') || c == CTRL('g')) return 0;
        if (c == 127 || c == CTRL('h')) { if (n == 0) return 0; n--; continue; }
        if (c == CTRL('u')) { n = 0; continue; }
        if (c >= 32 && c < 127 && n + 1 < cap && n < 200) out[n++] = (char)c;
    }
}

static const char *help_text[] = {
    "less - keys (N = optional count typed before the key)",
    "",
    "  q  Q  ZZ  Ctrl+C          quit",
    "  j  Enter  Down  e         N lines forward      k  y  Up       N lines back",
    "  space  f  z  PageDown     a screen forward     b  w  PageUp   a screen back",
    "  d  Ctrl+D                 half a screen fwd    u  Ctrl+U      half a screen back",
    "  g  <  Home                first line (or N)    G  >  End      last line (or N)",
    "  /RE                       search forward       ?RE            search backward",
    "  n                         repeat search        N              repeat, other way",
    "  -N                        line numbers on/off  :n  :p         next / previous file",
    "  Ctrl+L  r                 redraw               h  H           this help",
    "",
    "RE is an extended regular expression, as in grep -E. Options: -N -i -F -R -X.",
    "",
    "Press any key to go back.",
};

static void help(void) {
    obn = 0;
    puts_("\x1b[H\x1b[2J");
    for (size_t i = 0; i < sizeof help_text / sizeof *help_text; i++) {
        char b[24];
        snprintf(b, sizeof b, "\x1b[%zu;1H", i + 1);
        puts_(b);
        puts_(help_text[i]);
    }
    write_all(1, ob, obn);
    getkey();
}

/* ---- main loop ---- */
static int run(void) {
    long count = 0;
    int zz = 0;
    for (;;) {
        draw();
        int c = getkey();
        if (c >= '0' && c <= '9') {
            count = count * 10 + (c - '0');
            snprintf(msg, sizeof msg, ":%ld", count);
            continue;
        }
        long n = count ? count : 1;
        long given = count;
        count = 0;
        if (c != 'Z') zz = 0;
        int half = text_rows() / 2 > 0 ? text_rows() / 2 : 1;
        switch (c) {
        case 'q': case 'Q': case CTRL('c'): return 0;
        case 'Z': if (zz) return 0; zz = 1; break;
        case 'j': case '\r': case '\n': case K_DOWN: case 'e': case CTRL('n'): case CTRL('e'): down(n); break;
        case 'k': case 'y': case K_UP: case CTRL('p'): case CTRL('y'): case CTRL('k'): up(n); break;
        case ' ': case 'f': case 'z': case K_PGDN: case CTRL('f'): case CTRL('v'): down(n * text_rows()); break;
        case 'b': case 'w': case K_PGUP: case CTRL('b'): up(n * text_rows()); break;
        case 'd': case CTRL('d'): down(n * half); break;
        case 'u': case CTRL('u'): up(n * half); break;
        case 'g': case '<': case K_HOME: goto_line(given ? (size_t)given - 1 : 0); break;
        case 'G': case '>': case K_END:
            if (given) goto_line((size_t)given - 1);
            else goto_end();
            break;
        case CTRL('l'): case 'r': case 'R': obn = 0; write_all(1, "\x1b[2J", 4); break;
        case 'h': case 'H': help(); break;
        case '/': case '?': {
            char p[256];
            if (!prompt(c == '/' ? "/" : "?", p, sizeof p)) break;
            if (p[0]) {
                char e[128];
                struct re *r = re_compile(p, RE_EXTENDED | (opt_icase ? RE_ICASE : 0), e, sizeof e);
                if (!r) { snprintf(msg, sizeof msg, "bad pattern: %s", e); break; }
                if (pat) re_free(pat);
                pat = r;
            }
            pat_dir = c == '/' ? 1 : -1;
            search(pat_dir);
            break;
        }
        case 'n': search(pat_dir); break;
        case 'N': search(-pat_dir); break;
        case '-': {
            int o = getkey();
            if (o == 'N') { opt_num = !opt_num; top_sub = 0; }
            else if (o == 'i') { opt_icase = !opt_icase; snprintf(msg, sizeof msg, "ignore case %s (for new searches)", opt_icase ? "on" : "off"); }
            else snprintf(msg, sizeof msg, "options that can be toggled: -N -i");
            break;
        }
        case ':': {
            int o = getkey();
            int to = o == 'n' ? cur_file + 1 : o == 'p' ? cur_file - 1 : -1;
            if (o == 'q') return 0;
            if (o != 'n' && o != 'p') break;
            if (nfiles < 2 || to < 0 || to >= nfiles) { snprintf(msg, sizeof msg, "No %s file", o == 'n' ? "next" : "previous"); break; }
            if (open_input_file(to) < 0) snprintf(msg, sizeof msg, "%s: %s", files[to], strerror(errno));
            top_line = 0;
            top_sub = 0;
            break;
        }
        default:
            if (c < 127 && c >= 32) snprintf(msg, sizeof msg, "unknown key '%c' (h for help, q to quit)", c);
            break;
        }
    }
}

static void parse_flags(const char *s, int *bad) {
    for (; *s; s++) {
        switch (*s) {
        case 'N': opt_num = 1; break;
        case 'i': case 'I': opt_icase = 1; break;
        case 'F': opt_quit_one = 1; break;
        case 'R': case 'r': case 'X': case 'S': case 'M': case 'm': case 's': opt_dummy = 1; break;
        case '-': case ' ': break;
        default: if (bad) *bad = *s; break;
        }
    }
}

static int cat_all(void) {
    int status = 0;
    if (!nfiles) { int w; return copy_fd(0, 1, &w) < 0; }
    for (int i = 0; i < nfiles; i++) {
        int fd = open_input(files[i]);
        if (fd < 0) { status = 1; continue; }
        int w = 0;
        if (copy_fd(fd, 1, &w) < 0) { warn("%s", w ? "write error" : files[i]); status = 1; }
        if (fd) close(fd);
    }
    return status;
}

int main(int argc, char **argv) {
    const char *env = getenv("LESS");
    if (env) parse_flags(env, NULL);
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        if (!strcmp(argv[i], "--help")) {
            printf("usage: less [-N] [-i] [-F] [-R] [-X] [FILE...]\n");
            for (size_t k = 2; k < sizeof help_text / sizeof *help_text - 2; k++) printf("%s\n", help_text[k]);
            return 0;
        }
        int bad = 0;
        parse_flags(argv[i] + 1, &bad);
        if (bad) { fprintf(stderr, "less: unknown option -%c\nusage: less [-N] [-i] [-F] [-R] [-X] [FILE...]\n", bad); return 2; }
    }
    files = argv + i;
    nfiles = argc - i;
    if (!isatty(1)) return cat_all();
    int from_files = nfiles > 0 && strcmp(files[0], "-");
    if (from_files && isatty(0)) tty = 0;
    else if (isatty(2)) tty = 2;
    else tty = open("/dev/tty", O_RDONLY | O_CLOEXEC);
    if (tty < 0 || tcgetattr(tty, &saved) < 0) return cat_all();   /* no keyboard: just print */
    if (!nfiles && isatty(0)) { fprintf(stderr, "less: missing file name (standard input is the terminal)\n"); return 2; }

    int start = 0;
    while (start < nfiles && open_input_file(start) < 0) { warn("%s", files[start]); start++; }
    if (nfiles && start == nfiles) return 1;
    if (!nfiles) open_input_file(0);
    get_size();
    if (opt_quit_one && nfiles <= 1) {          /* -F: fits on one screen? then just print it */
        ensure((size_t)text_rows());
        int r = 0;
        for (size_t l = 0; l < nlines && r <= text_rows(); l++) r += line_rows(l);
        if (at_eof && r <= text_rows()) {
            for (size_t l = 0; l < nlines; l++) { fwrite(line[l], 1, len[l], stdout); putchar('\n'); }
            return 0;
        }
    }
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGINT, on_signal);
    set_raw();
    write_all(1, "\x1b[2J", 4);
    run();
    restore();
    close_input();
    return 0;
}
