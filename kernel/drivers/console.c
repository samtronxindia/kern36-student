/* Framebuffer text console on the UEFI GOP linear framebuffer.
 *
 * Runs before the memory manager: the framebuffer is reached through the bootloader's
 * HHDM mapping (phys_to_virt) and all state lives in static storage.
 *
 * Design:
 *   - Virtual consoles: each of the CONSOLE_VTS consoles (tty1..tty4) has its own cell grid
 *     and terminal emulator state (struct vt_emu, vtemu.c: cursor, colours, the escape
 *     sequence being parsed). Output to a console only changes its cells; only the ACTIVE
 *     console is drawn, and console_vt_switch() redraws the whole screen from the new
 *     console's cells. Console 0 is the boot console: kernel messages (the printk sink)
 *     go there, and its grid is in .bss; the others are kmalloc'ed when first needed.
 *   - `screen` is what has actually been drawn. render() diffs the active console's cells
 *     against it and redraws only the cells that differ. Video memory is never read back:
 *     on real hardware the framebuffer is uncached or write-combined and reads are
 *     extremely slow, and the diff also skips the blank right-hand side of most log lines
 *     when scrolling.
 *   - The cursor is an underline folded into the cell value (CELL_CURSOR), so moving it is
 *     just two cell differences.
 *   - Pixels are packed from 0xRRGGBB using the bootloader's red/green/blue shift and size
 *     fields (real panels are usually BGRX: red_shift 16, blue_shift 0), and rows are
 *     addressed with fb->pitch, which may be larger than width*4.
 *   - Glyphs are 8x16, scaled by an integer factor chosen from the resolution
 *     (see pick_scale()); console_set_font_scale() overrides it (for every console).
 *   - Every entry point runs with interrupts disabled: a key press (interrupt) may switch
 *     consoles, and must not do so in the middle of a redraw.
 */
#include <kernel/console.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <stdint.h>
#include "font8x16.h"
#include "vtemu.h"

#define FONT_W 8
#define FONT_H 16
/* Grid capacity. 240x90 covers 1920x1440 at 1x and every larger mode at the automatic
 * scale; bigger grids are clamped (the right/bottom margin then stays unused). */
#define MAX_COLS 240
#define MAX_ROWS 90

#define CELL_CURSOR (1ULL << 56)
#define CELL_NONE   (~0ULL) /* never equal to a real cell: forces a redraw */

/* Virtual consoles (docs/io.md section 6): each has its own cell grid and emulator state
 * (vtemu.c). Only the active one is drawn. Console 0 (tty1, also where kernel messages go)
 * lives in .bss because it works before the memory manager; the others are allocated when
 * the terminals are first opened (console_vt_alloc). */
static vt_cell text0[MAX_ROWS * MAX_COLS];
static vt_cell screen[MAX_ROWS * MAX_COLS];   /* what the framebuffer shows now */
static struct vt_emu vts[CONSOLE_VTS];
static int vt_present[CONSOLE_VTS];
static int active;                            /* the console on the screen */

static struct {
    int ready;
    uint8_t *fb;          /* HHDM virtual address */
    uint32_t width, height, pitch;
    uint8_t rs, rz, gs, gz, bs, bz; /* channel shifts and sizes */
    int scale, cols, rows;
} con;

static uint32_t chan(uint32_t v8, uint8_t size, uint8_t shift) {
    uint32_t v = size >= 8 ? v8 << (size - 8) : v8 >> (8 - size);
    return v << shift;
}

static uint32_t pack(uint32_t rgb) {
    return chan((rgb >> 16) & 0xFF, con.rz, con.rs) | chan((rgb >> 8) & 0xFF, con.gz, con.gs) |
           chan(rgb & 0xFF, con.bz, con.bs);
}

static void draw_cell(int col, int row, vt_cell c) {
    unsigned ch = VT_CELL_CH(c);
    const uint8_t *glyph = font8x16[(ch >= FONT8X16_FIRST && ch <= FONT8X16_LAST)
                                    ? ch - FONT8X16_FIRST : FONT8X16_REPLACEMENT];
    uint32_t fg = pack(VT_CELL_FG(c));
    uint32_t bg = pack(VT_CELL_BG(c));
    int s = con.scale;
    uint8_t *base = con.fb + (uint64_t)row * FONT_H * s * con.pitch + (uint64_t)col * FONT_W * s * 4;
    for (int y = 0; y < FONT_H; y++) {
        uint8_t bits = glyph[y];
        if ((c & CELL_CURSOR) && y >= FONT_H - 2) bits = 0xFF; /* underline cursor */
        for (int sy = 0; sy < s; sy++) {
            uint32_t *p = (uint32_t *)(base + (uint64_t)(y * s + sy) * con.pitch);
            for (int x = 0; x < FONT_W; x++) {
                uint32_t px = (bits & (0x80 >> x)) ? fg : bg;
                for (int sx = 0; sx < s; sx++) *p++ = px;
            }
        }
    }
}

/* Bring the framebuffer in line with the active console's cells + cursor, touching only
 * changed cells. Interrupts are disabled (the keyboard interrupt may switch consoles). */
static void render(void) {
    struct vt_emu *v = &vts[active];
    if (!con.ready || !vt_present[active]) return;
    int cur = v->cy * con.cols + v->cx;
    for (int r = 0; r < con.rows; r++) {
        vt_cell *t = &v->text[r * con.cols], *sc = &screen[r * con.cols];
        for (int c = 0; c < con.cols; c++) {
            vt_cell want = t[c];
            if (v->cursor_on && r * con.cols + c == cur) want |= CELL_CURSOR;
            if (sc[c] != want) { draw_cell(c, r, want); sc[c] = want; }
        }
    }
}

/* Paint every pixel (including the margin right/below the grid) with the background. */
static void clear_pixels(void) {
    uint32_t bg = vts[active].bg;
    uint32_t px = pack(bg);
    for (uint32_t y = 0; y < con.height; y++) {
        uint32_t *p = (uint32_t *)(con.fb + (uint64_t)y * con.pitch);
        for (uint32_t x = 0; x < con.width; x++) p[x] = px;
    }
    vt_cell b = VT_CELL(' ', vts[active].fg, bg);
    for (int i = 0; i < con.rows * con.cols; i++) screen[i] = b;
}

static int pick_scale(uint32_t w, uint32_t h) {
    /* 8x16 glyphs are ~2 mm tall on a 15.6" 1920x1080 panel; double them there.
     * >= 3840 wide (4K) gets 3x, >= 1920x1000 gets 2x, anything smaller stays 1x. */
    if (w >= 3840 && h >= 2000) return 3;
    if (w >= 1920 && h >= 1000) return 2;
    return 1;
}

static void set_geometry(int scale) {
    con.scale = scale;
    con.cols = (int)(con.width / (FONT_W * scale));
    con.rows = (int)(con.height / (FONT_H * scale));
    if (con.cols > MAX_COLS) con.cols = MAX_COLS;
    if (con.rows > MAX_ROWS) con.rows = MAX_ROWS;
}

static void console_sink(const char *s, size_t len) { console_write(s, len); }

int console_init(const struct boot_framebuffer *fb) {
    if (!fb || !fb->phys_addr || fb->bpp != 32 || fb->width < FONT_W || fb->height < FONT_H ||
        fb->pitch < fb->width * 4)
        return -1;
    con.fb = phys_to_virt(fb->phys_addr);
    con.width = fb->width;
    con.height = fb->height;
    con.pitch = fb->pitch;
    if (fb->red_size == 0 && fb->green_size == 0 && fb->blue_size == 0) {
        /* Bootloader did not fill the mask fields: assume GOP PixelBlueGreenRedReserved8BitPerColor. */
        con.rs = 16; con.gs = 8; con.bs = 0; con.rz = con.gz = con.bz = 8;
    } else {
        con.rs = fb->red_shift; con.rz = fb->red_size;
        con.gs = fb->green_shift; con.gz = fb->green_size;
        con.bs = fb->blue_shift; con.bz = fb->blue_size;
    }
    set_geometry(pick_scale(con.width, con.height));
    vte_init(&vts[0], text0, con.cols, con.rows, vt_ansi_palette[7], vt_ansi_palette[0]);
    vt_present[0] = 1;
    active = 0;
    clear_pixels();
    con.ready = 1;
    render();
    printk_register_sink(console_sink, 0);
    kprintf("console: %ux%u pitch %u, rgb shifts %u/%u/%u, font 8x16 x%d -> %dx%d cells\n",
            con.width, con.height, con.pitch, con.rs, con.gs, con.bs, con.scale, con.cols, con.rows);
    /* Screen-only colour check (not sent to serial): if "red" does not look red on a real
     * panel, the bootloader's channel shift fields are wrong. */
    static const char check[] = "console: colour check: \x1b[41;97m red \x1b[0m \x1b[42;97m green \x1b[0m "
                                "\x1b[44;97m blue \x1b[0m \x1b[47;30m white \x1b[0m "
                                "\x1b[91mbright red\x1b[0m \x1b[1;32mbold green\x1b[0m\n";
    console_write(check, sizeof check - 1);
    return 0;
}

void console_vt_write(int vt, const char *s, size_t len) {
    if (!con.ready || vt < 0 || vt >= CONSOLE_VTS) return;
    uint64_t f = irq_save();
    if (vt_present[vt]) {
        vte_write(&vts[vt], s, len);
        if (vt == active) render();   /* an inactive console only updates its cells */
    }
    irq_restore(f);
}

void console_write(const char *s, size_t len) { console_vt_write(0, s, len); }

void console_putc(char c) { console_write(&c, 1); }

void console_clear(void) {
    if (!con.ready) return;
    uint64_t f = irq_save();
    vte_clear(&vts[0]);
    if (active == 0) { clear_pixels(); render(); }
    irq_restore(f);
}

void console_set_color(uint32_t fg_rgb, uint32_t bg_rgb) {
    if (!con.ready) return;
    uint64_t f = irq_save();
    vte_set_color(&vts[0], fg_rgb, bg_rgb);
    irq_restore(f);
}

int console_set_font_scale(int scale) {
    if (!con.ready || scale < 1 || scale > 8) return -1;
    if (con.width / (FONT_W * (uint32_t)scale) < 1 || con.height / (FONT_H * (uint32_t)scale) < 1)
        return -1;
    uint64_t f = irq_save();
    set_geometry(scale);
    for (int i = 0; i < CONSOLE_VTS; i++)
        if (vt_present[i]) vte_resize(&vts[i], con.cols, con.rows);
    clear_pixels();
    render();
    irq_restore(f);
    return 0;
}

void console_get_size(int *cols, int *rows) {
    if (cols) *cols = con.ready ? con.cols : 0;
    if (rows) *rows = con.ready ? con.rows : 0;
}

/* ---- virtual consoles ---------------------------------------------------------------- */

int console_vt_alloc(int vt) {
    if (vt < 0 || vt >= CONSOLE_VTS) return -1;
    if (vt_present[vt] || !con.ready) return 0;   /* no framebuffer: nothing to keep */
    vt_cell *buf = kmalloc(sizeof(vt_cell) * MAX_ROWS * MAX_COLS);
    if (!buf) return -1;
    uint64_t f = irq_save();
    vte_init(&vts[vt], buf, con.cols, con.rows, vts[0].def_fg, vts[0].def_bg);
    vt_present[vt] = 1;
    irq_restore(f);
    return 0;
}

int console_vt_active(void) { return active; }

int console_vt_switch(int vt) {
    if (vt < 0 || vt >= CONSOLE_VTS) return -1;
    uint64_t f = irq_save();
    if (con.ready && !vt_present[vt]) { irq_restore(f); return -1; }
    if (vt != active) {
        active = vt;
        /* Redraw the whole screen from the new console's cells: forget what is drawn. */
        for (int i = 0; i < con.rows * con.cols; i++) screen[i] = CELL_NONE;
        render();
    }
    irq_restore(f);
    return 0;
}
