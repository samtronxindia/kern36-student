/* PS/2 (i8042) keyboard. Implemented by DRIVERS (kernel/drivers/ps2kbd.c).
 * The Nitro 5's internal keyboard is presented by the embedded controller as a PS/2 device. */
#ifndef KERNEL_KEYBOARD_H
#define KERNEL_KEYBOARD_H
int keyboard_init(void);         /* init i8042, register IRQ1 via irq_register_isa; 0 ok */
int keyboard_getchar(void);      /* next ASCII char from the buffer, -1 if empty (non-blocking) */
int keyboard_read_blocking(void);/* hlt-waits for a char; needs interrupts enabled */
/* Additions (drivers): 1 if keys arrive via IRQ1, 0 if the driver is polling. Arrows,
 * Home/End/Ins/Del/PgUp/PgDn are delivered as ANSI escape sequences (ESC [ A etc.),
 * Backspace as '\b', Enter as '\n', Ctrl+letter as 0x01..0x1a. */
int keyboard_using_irq(void);
/* Additions (I/O, for the terminal). With a hook set, decoded key bytes (the same bytes
 * keyboard_getchar would return) are passed to fn instead of being buffered; fn runs in
 * interrupt context (IRQ1) or from keyboard_poll(), always with interrupts disabled.
 * Bytes already buffered are handed to fn when it is installed. NULL restores buffering. */
void keyboard_set_input_hook(void (*fn)(const char *s, unsigned n));
/* Drain the controller now (for a timer-tick fallback when IRQ1 is not working). */
void keyboard_poll(void);
/* Addition (usb): feed bytes decoded by another keyboard driver (USB HID) into the same
 * path as PS/2 keys (the terminal's input hook, else the buffer keyboard_getchar reads).
 * Same byte conventions as above. Any context, interrupts may be on or off. */
void keyboard_inject(const char *s, unsigned n);
/* Addition (virtual consoles, <kernel/vt.h>). Both drivers recognise the console switch keys
 * (Alt+F1..F4, Ctrl+Alt+F1..F4, Alt+Left/Right) and, instead of producing bytes, pass the
 * action (vt_key_action) to keyboard_switch(), which calls the hook set here (the terminal
 * layer, interrupts disabled) or does nothing when no hook is set (the kernel shell). */
void keyboard_set_switch_hook(void (*fn)(int action));
void keyboard_switch(int action);
#endif
