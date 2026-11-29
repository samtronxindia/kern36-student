/* more - page through text one screenful at a time.   more [FILE...]
 * Keys: space or f = next page, Enter or j = next line, d = half page, q = quit,
 * / = search forward for a string, h = help. When standard output is not a terminal it
 * simply copies its input (like cat). Keys are read from the terminal (standard error or
 * /dev/tty), so "ls -l | more" works. Long lines wrap; tabs expand to 8 columns. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <err.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include "util.h"

static int tty = -1;
static struct termios saved;
static int raw;
static int rows = 24, cols = 80;

static void restore(void) {
    if (raw) tcsetattr(tty, TCSADRAIN, &saved);
    raw = 0;
}

static int getkey(void) {
    unsigned char c;
    for (;;) {
        ssize_t n = read(tty, &c, 1);
        if (n == 1) return c;
        if (n < 0 && errno == EINTR) continue;
        return 'q';
    }
}

/* Width on screen of the line in characters (with wrapping counted as extra rows). */
static int screen_rows(const char *s, size_t len) {
    int col = 0, r = 1;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\t') col = (col + 8) & ~7;
        else if (s[i] == 0x1b) { while (i < len && !((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z'))) i++; continue; }
        else if ((unsigned char)s[i] >= 32 && (s[i] & 0xc0) != 0x80) col++;
        if (col >= cols) { r++; col = col > cols ? col - cols : 0; }
    }
    return r;
}

static int page(FILE *f, const char *name, long long total) {
    char *line = 0;
    size_t cap = 0;
    ssize_t n;
    int used = 0;
    int limit = rows - 1;
    long long done = 0;
    char search[256] = "";
    int searching = 0;
    while ((n = getline(&line, &cap, f)) > 0) {
        done += n;
        if (searching) {                 /* skip ahead to the next line containing it */
            if (!strstr(line, search)) continue;
            searching = 0;
            used = 0;
        }
        int r = screen_rows(line, (size_t)n - (line[n - 1] == '\n'));
        if (used + r > limit && used > 0) {
            for (;;) {
                if (total > 0) printf("\x1b[7m--More--(%lld%%)%s%s\x1b[0m", done * 100 / total, name ? " " : "", name ? name : "");
                else printf("\x1b[7m--More--\x1b[0m");
                fflush(stdout);
                int k = getkey();
                printf("\r\x1b[K");
                if (k == 'q' || k == 'Q' || k == 3) { free(line); return 1; }
                if (k == ' ' || k == 'f') { used = 0; limit = rows - 1; break; }
                if (k == '\r' || k == '\n' || k == 'j') { used = limit - 1; break; }
                if (k == 'd') { used = limit - rows / 2; break; }
                if (k == '/') {
                    restore();
                    printf("/");
                    fflush(stdout);
                    size_t sl = 0;
                    int ch;
                    while ((ch = getkey()) != '\n' && ch != '\r' && ch != 'q' && sl < sizeof search - 1) {
                        search[sl++] = (char)ch;
                    }
                    search[sl] = 0;
                    struct termios t = saved;
                    cfmakeraw(&t);
                    t.c_oflag |= OPOST;
                    if (tcsetattr(tty, TCSADRAIN, &t) == 0) raw = 1;
                    printf("\r\x1b[K");
                    if (sl) { searching = 1; used = 0; }
                    break;
                }
                if (k == 'h' || k == '?') {
                    printf("space: next page  enter: next line  d: half page  /text: search  q: quit\n");
                    continue;
                }
            }
            if (searching) {
                if (!strstr(line, search)) continue;
                searching = 0;
            }
        }
        fwrite(line, 1, (size_t)n, stdout);
        if (line[n - 1] != '\n') putchar('\n');
        used += r;
    }
    free(line);
    return 0;
}

int main(int argc, char **argv) {
    int status = 0;
    char *dash[] = { "-", 0 };
    char **files = argc > 1 ? argv + 1 : dash;
    if (argc > 1 && !strcmp(argv[1], "--help")) { printf("usage: more [FILE...]\n"); return 0; }
    if (!isatty(1)) {
        for (; *files; files++) {
            int fd = open_input(*files);
            if (fd < 0) { status = 1; continue; }
            int which = 0;
            if (copy_fd(fd, 1, &which) < 0) { warn("%s", which ? "write error" : *files); status = 1; }
            if (fd) close(fd);
        }
        return status;
    }
    tty = isatty(2) ? 2 : open("/dev/tty", O_RDONLY | O_CLOEXEC);
    if (tty < 0 || tcgetattr(tty, &saved) < 0) tty = -1;
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 2) { rows = ws.ws_row; cols = ws.ws_col; }
    if (tty >= 0) {
        struct termios t = saved;
        cfmakeraw(&t);
        t.c_oflag |= OPOST;   /* keep "\n" -> "\r\n" on output */
        if (tcsetattr(tty, TCSADRAIN, &t) == 0) raw = 1;
    } else {
        rows = 1 << 30;      /* no keyboard to ask: just print */
    }
    int nfiles = argc > 1 ? argc - 1 : 1;
    for (; *files; files++) {
        FILE *f = strcmp(*files, "-") ? fopen(*files, "r") : stdin;
        if (!f) { restore(); warn("%s", *files); status = 1; continue; }
        struct stat st;
        long long total = fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) ? st.st_size : 0;
        if (nfiles > 1) printf("::::::::::::::\n%s\n::::::::::::::\n", *files);
        int quit = page(f, nfiles > 1 ? *files : 0, total);
        if (f != stdin) fclose(f);
        if (quit) break;
    }
    restore();
    fflush(stdout);
    return status;
}
