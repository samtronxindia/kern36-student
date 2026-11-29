/* Framebuffer text console. Implemented by DRIVERS (kernel/drivers/console.c). */
#ifndef KERNEL_CONSOLE_H
#define KERNEL_CONSOLE_H
#include <stddef.h>
#include <stdint.h>
#include <bootinfo.h>
#include <kernel/vt.h>
/* Works before the memory manager is up: uses only the HHDM mapping of the framebuffer and
 * static storage. Registers itself as a printk sink (replaces_early=0). Handles \n \r \b \t,
 * wrapping and scrolling. Returns 0, or -1 if there is no usable framebuffer. */
int console_init(const struct boot_framebuffer *fb);
void console_putc(char c);
void console_write(const char *s, size_t len);
void console_clear(void);
void console_set_color(uint32_t fg_rgb, uint32_t bg_rgb); /* 0xRRGGBB */

/* Additions (drivers). console_set_color also sets the colours restored by ANSI SGR 0/39/49.
 * console_write understands ESC[...m (SGR 30-37/90-97 fg, 40-47/100-107 bg, 0, 1, 22, 39,
 * 49), ESC[J, ESC[K, ESC[H and ESC[A/B/C/D. '\b' is destructive (erases the cell).
 * Glyphs are 8x16 scaled by an integer factor picked from the resolution (1x below
 * 1920x1000, 2x up to 4K, 3x at >= 3840x2000); this overrides it (1..8) and clears. */
int console_set_font_scale(int scale);
void console_get_size(int *cols, int *rows); /* 0x0 if no console */

/* Additions (virtual consoles, docs/io.md section 6). CONSOLE_VTS consoles, numbered from 0
 * (= tty1, the boot console: console_write and kernel messages go there). Each keeps its
 * own cells, cursor, colours and escape-parser state; only the active one is drawn.
 * console_vt_alloc: create console vt's cell grid (kmalloc; process context, not from an
 * interrupt), 0 ok (also when there is no framebuffer), -1 no memory or bad number.
 * console_vt_write: output to console vt (drawn only if it is the active one).
 * console_vt_switch: make vt the active console and redraw the whole screen from its
 * cells; any context (the keyboard interrupt calls it); -1 if vt does not exist. */
#define CONSOLE_VTS VT_COUNT
int console_vt_alloc(int vt);
void console_vt_write(int vt, const char *s, size_t len);
int console_vt_switch(int vt);
int console_vt_active(void);
#endif
