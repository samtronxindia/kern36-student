/* Host unit test of the virtual console terminal emulator (kernel/drivers/vtemu.c). */
#include <stdio.h>
#include <string.h>
#include "vtemu.h"

static int pass, fail;
#define CHECK(c, n) do { if (c) pass++; else { fail++; printf("FAIL %s (line %d)\n", n, __LINE__); } } while (0)

#define COLS 20
#define ROWS 5
#define FG 0xAAAAAA
#define BG 0x000000
static vt_cell buf1[COLS * ROWS], buf2[COLS * ROWS];

static void put(struct vt_emu *v, const char *s) { vte_write(v, s, strlen(s)); }

/* Row r as a string, trailing blanks removed. */
static const char *row(const struct vt_emu *v, int r) {
    static char out[COLS + 1];
    for (int c = 0; c < v->cols; c++) out[c] = (char)VT_CELL_CH(v->text[r * v->cols + c]);
    out[v->cols] = 0;
    for (int c = v->cols - 1; c >= 0 && out[c] == ' '; c--) out[c] = 0;
    return out;
}
static vt_cell cell(const struct vt_emu *v, int r, int c) { return v->text[r * v->cols + c]; }

int main(void) {
    struct vt_emu a, b;
    vte_init(&a, buf1, COLS, ROWS, FG, BG);
    CHECK(a.cx == 0 && a.cy == 0 && !strcmp(row(&a, 0), ""), "starts blank at home");
    CHECK(VT_CELL_FG(cell(&a, 0, 0)) == FG && VT_CELL_BG(cell(&a, 0, 0)) == BG, "blank cells in the default colours");
    put(&a, "hello\r\nworld");
    CHECK(!strcmp(row(&a, 0), "hello") && !strcmp(row(&a, 1), "world"), "text and CR LF");
    CHECK(a.cx == 5 && a.cy == 1, "cursor after the text");
    put(&a, "\b\bX");
    CHECK(!strcmp(row(&a, 1), "worX"), "destructive backspace");
    put(&a, "\tT");
    CHECK(a.cx == 9 && cell(&a, 1, 8) == VT_CELL('T', FG, BG), "tab to column 8");

    /* deferred wrap at the last column */
    vte_init(&a, buf1, COLS, ROWS, FG, BG);
    put(&a, "01234567890123456789");
    CHECK(a.cy == 0 && a.cx == COLS - 1 && a.wrap_pending, "full row: cursor stays, wrap pending");
    put(&a, "\r\n");
    CHECK(a.cy == 1 && a.cx == 0, "CR LF after a full row: no blank line");
    put(&a, "01234567890123456789Z");
    CHECK(!strcmp(row(&a, 2), "Z"), "the next character wraps");

    /* scrolling */
    vte_init(&a, buf1, COLS, ROWS, FG, BG);
    put(&a, "1\n2\n3\n4\n5\n6");
    CHECK(!strcmp(row(&a, 0), "2") && !strcmp(row(&a, 3), "5") && a.cy == ROWS - 1, "scrolls up at the bottom");

    /* escape sequences */
    vte_init(&a, buf1, COLS, ROWS, FG, BG);
    put(&a, "\x1b[3;5HX");
    CHECK(cell(&a, 2, 4) == VT_CELL('X', FG, BG), "CSI row;col H");
    put(&a, "\x1b[31mR\x1b[1mB\x1b[0mN");
    CHECK(VT_CELL_FG(cell(&a, 2, 5)) == vt_ansi_palette[1], "SGR 31 red");
    CHECK(VT_CELL_FG(cell(&a, 2, 6)) == vt_ansi_palette[9], "SGR 1 bold = bright");
    CHECK(VT_CELL_FG(cell(&a, 2, 7)) == FG, "SGR 0 resets");
    put(&a, "\x1b[44m \x1b[49m");
    CHECK(VT_CELL_BG(cell(&a, 2, 8)) == vt_ansi_palette[4], "SGR 44 blue background");
    put(&a, "\x1b[H\x1b[2J");
    CHECK(a.cx == 0 && a.cy == 0 && !strcmp(row(&a, 2), ""), "home + erase display");
    put(&a, "abcdef\x1b[3D\x1b[K");
    CHECK(!strcmp(row(&a, 0), "abc"), "cursor left + erase to end of line");
    put(&a, "\x1b[?25l\x1b[?1049hok");
    CHECK(!strcmp(row(&a, 0), "abcok"), "private modes are swallowed");
    put(&a, "\x1b(Bq");
    CHECK(!strcmp(row(&a, 0), "abcokBq"), "ESC + another byte: both dropped");
    put(&a, "\x1b[5B\x1b[99C*");
    CHECK(a.cy == ROWS - 1 && cell(&a, ROWS - 1, COLS - 1) == VT_CELL('*', FG, BG), "movement clamps at the edges");

    /* two consoles: separate cells, cursors, colours and half-parsed sequences */
    vte_init(&a, buf1, COLS, ROWS, FG, BG);
    vte_init(&b, buf2, COLS, ROWS, FG, BG);
    put(&a, "one\x1b[32");          /* a is in the middle of an escape sequence */
    put(&b, "two\r\nlines");
    put(&a, "mgreen");
    CHECK(!strcmp(row(&a, 0), "onegreen") && VT_CELL_FG(cell(&a, 0, 3)) == vt_ansi_palette[2],
          "console a finishes its own escape sequence");
    CHECK(!strcmp(row(&b, 0), "two") && !strcmp(row(&b, 1), "lines") && b.cy == 1 && b.cx == 5,
          "console b: own cells and cursor");
    CHECK(VT_CELL_FG(cell(&b, 1, 0)) == FG, "console b: colours untouched by a");
    CHECK(a.cy == 0 && a.cx == 8, "console a: cursor untouched by b");

    /* clear, colours, resize */
    vte_set_color(&a, 0xFFFFFF, 0x0000AA);
    vte_clear(&a);
    CHECK(cell(&a, 4, 19) == VT_CELL(' ', 0xFFFFFF, 0x0000AA) && a.cx == 0, "clear in the new colours");
    vte_resize(&a, 10, 3);
    put(&a, "0123456789ab");
    CHECK(a.cols == 10 && !strcmp(row(&a, 1), "ab"), "resize: new width");
    vte_resize(&a, COLS, ROWS);
    put(&a, "ab\x1b" "7\x1b[999;999H\x1b" "8c");
    CHECK(!strcmp(row(&a, 0), "abc") && a.cy == 0 && a.cx == 3, "ESC 7, ESC 8: cursor saved and restored");
    put(&a, "\x1b[999;999H\x1b" "7");
    vte_resize(&a, 10, 3);
    put(&a, "\x1b" "8");
    CHECK(a.cx == 9 && a.cy == 2, "ESC 8 after the screen became smaller stays on it");
    struct vt_emu z;
    vte_init(&z, buf2, 0, 0, FG, BG);
    put(&z, "nothing");
    CHECK(z.cx == 0, "a console without cells ignores output");

    printf("vtemu: %d passed, %d failed\n", pass, fail);
    return fail != 0;
}
