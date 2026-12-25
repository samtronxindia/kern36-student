/* Terminal emulator of one virtual console on a cell grid. See vtemu.h. This is the parser
 * that used to live inside console.c, moved here unchanged in behaviour so that every
 * virtual console can have its own copy of the state (cells, cursor, colours, the half-read
 * escape sequence) and so that it can be tested on the host. */
#include "vtemu.h"
#include <kernel/string.h>

const uint32_t vt_ansi_palette[16] = {
    0x000000, 0xAA0000, 0x00AA00, 0xAA5500, 0x0000AA, 0xAA00AA, 0x00AAAA, 0xAAAAAA,
    0x555555, 0xFF5555, 0x55FF55, 0xFFFF55, 0x5555FF, 0xFF55FF, 0x55FFFF, 0xFFFFFF,
};

static inline vt_cell blank(const struct vt_emu *v) { return VT_CELL(' ', v->fg, v->bg); }

static void fill_cells(struct vt_emu *v, int from, int to) { /* [from, to) linear indices */
    vt_cell b = blank(v);
    for (int i = from; i < to; i++) v->text[i] = b;
}

static void scroll_up(struct vt_emu *v, int n) {
    if (n <= 0) return;
    if (n > v->rows) n = v->rows;
    unsigned long keep = (unsigned long)(v->rows - n) * (unsigned long)v->cols;
    memmove(v->text, v->text + (unsigned long)n * (unsigned long)v->cols, keep * sizeof(vt_cell));
    fill_cells(v, (int)keep, v->rows * v->cols);
}

static void newline(struct vt_emu *v) {
    v->cx = 0;
    if (++v->cy >= v->rows) { scroll_up(v, v->cy - v->rows + 1); v->cy = v->rows - 1; }
}

void vte_init(struct vt_emu *v, vt_cell *text, int cols, int rows, uint32_t fg, uint32_t bg) {
    memset(v, 0, sizeof *v);
    v->text = text;
    v->def_fg = v->fg = fg & 0xFFFFFF;
    v->def_bg = v->bg = bg & 0xFFFFFF;
    v->fg_idx = -1;
    v->cursor_on = 1;
    vte_resize(v, cols, rows);
}

void vte_resize(struct vt_emu *v, int cols, int rows) {
    v->cols = cols > 0 ? cols : 0;
    v->rows = rows > 0 ? rows : 0;
    vte_clear(v);
}

void vte_clear(struct vt_emu *v) {
    fill_cells(v, 0, v->rows * v->cols);
    v->cx = v->cy = 0;
    v->wrap_pending = 0;
}

void vte_set_color(struct vt_emu *v, uint32_t fg, uint32_t bg) {
    v->fg = v->def_fg = fg & 0xFFFFFF;
    v->bg = v->def_bg = bg & 0xFFFFFF;
    v->fg_idx = -1;
    v->bold = 0;
}

static void sgr(struct vt_emu *v) {
    if (v->esc_nparams == 0) v->esc_params[v->esc_nparams++] = 0;
    for (int i = 0; i < v->esc_nparams; i++) {
        int p = v->esc_params[i];
        if (p == 0) { v->fg = v->def_fg; v->bg = v->def_bg; v->fg_idx = -1; v->bold = 0; }
        else if (p == 1) { v->bold = 1; if (v->fg_idx >= 0) v->fg = vt_ansi_palette[v->fg_idx + 8]; }
        else if (p == 22) { v->bold = 0; if (v->fg_idx >= 0) v->fg = vt_ansi_palette[v->fg_idx]; }
        else if (p >= 30 && p <= 37) { v->fg_idx = p - 30; v->fg = vt_ansi_palette[v->fg_idx + (v->bold ? 8 : 0)]; }
        else if (p == 39) { v->fg = v->def_fg; v->fg_idx = -1; }
        else if (p >= 40 && p <= 47) v->bg = vt_ansi_palette[p - 40];
        else if (p == 49) v->bg = v->def_bg;
        else if (p >= 90 && p <= 97) { v->fg_idx = -1; v->fg = vt_ansi_palette[p - 90 + 8]; }
        else if (p >= 100 && p <= 107) v->bg = vt_ansi_palette[p - 100 + 8];
        /* anything else (italic, 256-colour, ...) is ignored */
    }
}

static void csi_final(struct vt_emu *v, char f) {
    int p0 = v->esc_nparams > 0 ? v->esc_params[0] : 0;
    int n = p0 > 0 ? p0 : 1;
    switch (f) {
    case 'm': sgr(v); break;
    case 'A': v->cy = v->cy - n < 0 ? 0 : v->cy - n; break;
    case 'B': v->cy = v->cy + n >= v->rows ? v->rows - 1 : v->cy + n; break;
    case 'C': v->cx = v->cx + n >= v->cols ? v->cols - 1 : v->cx + n; break;
    case 'D': v->cx = v->cx - n < 0 ? 0 : v->cx - n; break;
    case 'H': case 'f': {
        int r = p0 > 0 ? p0 - 1 : 0;
        int c = v->esc_nparams > 1 && v->esc_params[1] > 0 ? v->esc_params[1] - 1 : 0;
        v->cy = r < v->rows ? r : v->rows - 1;
        v->cx = c < v->cols ? c : v->cols - 1;
        break;
    }
    case 'J':
        if (p0 == 2 || p0 == 3) fill_cells(v, 0, v->rows * v->cols);
        else if (p0 == 0) fill_cells(v, v->cy * v->cols + v->cx, v->rows * v->cols);
        else if (p0 == 1) fill_cells(v, 0, v->cy * v->cols + v->cx + 1);
        break;
    case 'K': {
        int row = v->cy * v->cols;
        if (p0 == 0) fill_cells(v, row + v->cx, row + v->cols);
        else if (p0 == 1) fill_cells(v, row, row + v->cx + 1);
        else fill_cells(v, row, row + v->cols);
        break;
    }
    default: break; /* unsupported sequence: swallow it */
    }
}

void vte_putc(struct vt_emu *v, uint8_t c) {
    if (v->cols <= 0 || v->rows <= 0) return;
    /* Deferred wrap (VT100 "last column flag", as xterm and the Linux console do): a
     * character written into the last column leaves the cursor there, and the line wraps
     * only when the NEXT printable character arrives. Any control character or escape
     * sequence cancels the pending wrap. Full-screen programs rely on this: they fill a
     * row completely and then send "\r\n" - an immediate wrap would add a blank line and
     * scroll the screen. */
    int printable = v->esc_state == 0 && c >= 0x20 && c != 0x7f;
    if (!printable && c != 0x07) v->wrap_pending = 0;
    if (v->esc_state == 1) {
        if (c == '[') { v->esc_state = 2; v->esc_nparams = 0; v->esc_params[0] = 0; return; }
        v->esc_state = 0;
        if (c == '7') { v->save_x = v->cx; v->save_y = v->cy; }
        else if (c == '8') {   /* the screen may have become smaller since ESC 7 */
            v->cx = v->save_x < v->cols ? v->save_x : v->cols - 1;
            v->cy = v->save_y < v->rows ? v->save_y : v->rows - 1;
        }
        /* ESC + something else: drop both */
        return;
    }
    if (v->esc_state == 2) {
        if (c >= '0' && c <= '9') {
            if (v->esc_nparams == 0) { v->esc_nparams = 1; v->esc_params[0] = 0; }
            int *p = &v->esc_params[v->esc_nparams - 1];
            if (*p < 10000) *p = *p * 10 + (c - '0');
        } else if (c == ';') {
            if (v->esc_nparams == 0) v->esc_nparams = 1; /* leading ';' = empty first param */
            if (v->esc_nparams < 8) v->esc_params[v->esc_nparams++] = 0;
        } else if (c >= 0x40 && c <= 0x7E) {
            v->esc_state = 0;
            csi_final(v, (char)c);
        } else if (c == '?' || c == ' ') {
            /* private-mode marker / intermediate: accept and ignore */
        } else {
            v->esc_state = 0; /* malformed */
        }
        return;
    }
    switch (c) {
    case 0x1B: v->esc_state = 1; return;
    case '\n': newline(v); return;
    case '\r': v->cx = 0; return;
    case '\t': {
        int next = (v->cx + 8) & ~7;
        if (next >= v->cols) { newline(v); return; }
        fill_cells(v, v->cy * v->cols + v->cx, v->cy * v->cols + next);
        v->cx = next;
        return;
    }
    case '\b':
        /* Destructive backspace (moves back and blanks the cell) so that echoing the
         * keyboard's '\b' in a line editor erases the character; wraps to the previous row. */
        if (v->cx > 0) v->cx--;
        else if (v->cy > 0) { v->cy--; v->cx = v->cols - 1; }
        v->text[v->cy * v->cols + v->cx] = blank(v);
        return;
    case 0x07: return; /* BEL */
    default: break;
    }
    if (c < 0x20 || c == 0x7f) return; /* other control characters are not printed */
    if (v->wrap_pending) { v->wrap_pending = 0; newline(v); }
    v->text[v->cy * v->cols + v->cx] = VT_CELL(c, v->fg, v->bg);
    if (v->cx + 1 >= v->cols) v->wrap_pending = 1;
    else v->cx++;
}

void vte_write(struct vt_emu *v, const char *s, unsigned long n) {
    for (unsigned long i = 0; i < n; i++) vte_putc(v, (uint8_t)s[i]);
}
