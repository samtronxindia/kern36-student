/* The terminal emulator of one virtual console: turns the bytes a program writes (text,
 * control characters, ANSI escape sequences) into a grid of character cells.
 *
 * Pure code: no hardware, no locking, no allocation. The framebuffer console
 * (kernel/drivers/console.c) keeps one struct vt_emu per virtual console (tty1..tty4),
 * feeds each its own output, and draws the cells of the ACTIVE one; switching consoles is
 * just drawing another grid. Host unit test: kernel/tests/vt/host/test_vtemu.c.
 *
 * Understood: printable bytes (deferred wrap at the last column), \n \r \t \b (destructive)
 * BEL; ESC [ ... m (SGR 0, 1, 22, 30-37, 39, 40-47, 49, 90-97, 100-107), A B C D (cursor
 * movement), H f (position), J (erase display 0/1/2/3), K (erase line 0/1/2);
 * ESC 7 and ESC 8 (save and restore the cursor position). Anything else
 * (private modes such as ESC[?25l, other ESC sequences) is swallowed. There is no scroll
 * region and no alternate screen: full-screen programs redraw everything themselves. */
#ifndef KERNEL_DRIVERS_VTEMU_H
#define KERNEL_DRIVERS_VTEMU_H
#include <stdint.h>

/* Cell layout: bits 0-7 character, 8-31 fg 0xRRGGBB, 32-55 bg 0xRRGGBB, 56 cursor. */
typedef uint64_t vt_cell;
#define VT_CELL(ch, fg, bg) ((vt_cell)(uint8_t)(ch) | ((vt_cell)((fg) & 0xFFFFFF) << 8) | \
                             ((vt_cell)((bg) & 0xFFFFFF) << 32))
#define VT_CELL_CH(c) ((unsigned)((c) & 0xFF))
#define VT_CELL_FG(c) ((uint32_t)((c) >> 8) & 0xFFFFFF)
#define VT_CELL_BG(c) ((uint32_t)((c) >> 32) & 0xFFFFFF)

struct vt_emu {
    vt_cell *text;        /* rows * cols cells, row-major (the caller owns the memory) */
    int cols, rows;
    int cx, cy;           /* cursor position */
    int cursor_on;
    uint32_t fg, bg;      /* current colours 0xRRGGBB */
    uint32_t def_fg, def_bg;
    int fg_idx;           /* ANSI palette index of fg (0-7), or -1 for a custom colour */
    int bold;
    int wrap_pending;     /* a character went into the last column; wrap before the next one */
    int save_x, save_y;   /* the cursor saved by ESC 7 */
    int esc_state;        /* 0 normal, 1 saw ESC, 2 in CSI */
    int esc_params[8];
    int esc_nparams;
};

extern const uint32_t vt_ansi_palette[16];

/* Start empty (blank cells in the given colours), cursor at the top left. */
void vte_init(struct vt_emu *v, vt_cell *text, int cols, int rows, uint32_t fg, uint32_t bg);
/* New geometry (font size change): clears the grid, cursor home. cols*rows must fit. */
void vte_resize(struct vt_emu *v, int cols, int rows);
/* One output byte. */
void vte_putc(struct vt_emu *v, uint8_t c);
void vte_write(struct vt_emu *v, const char *s, unsigned long n);
/* Blank the grid, cursor home (the kernel shell's `clear`). */
void vte_clear(struct vt_emu *v);
/* New default colours (also what SGR 0/39/49 return to). */
void vte_set_color(struct vt_emu *v, uint32_t fg, uint32_t bg);
#endif
