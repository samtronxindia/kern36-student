/* Virtual consoles: the keys that switch between them. Implemented by DRIVERS
 * (kernel/drivers/vtkeys.c, pure code shared by the PS/2 and the USB keyboard drivers; host
 * unit test in kernel/tests/vt/host/). The consoles themselves are kernel/drivers/console.c
 * (screens) and kernel/tty/tty.c (terminals tty1..tty4); docs/io.md section 6.
 *
 * Switch keys (the Linux console's, plus a form that works where F-keys are awkward):
 *   Alt+F1..Alt+F4, Ctrl+Alt+F1..Ctrl+Alt+F4    console 1..4
 *   Alt+Left, Alt+Right (also Ctrl+Alt+...)      previous / next console, wrapping around
 * Either Alt key counts (the Option key of a Mac keyboard in UTM). With a GUI key (Windows,
 * Command) held nothing switches. Alt+F5..Alt+F12 are swallowed (no such console). */
#ifndef KERNEL_VT_H
#define KERNEL_VT_H

#define VT_COUNT 4                 /* tty1..tty4 */

/* Abstract keys: F1..F12 are 1..12. */
#define VTKEY_LEFT  0x100
#define VTKEY_RIGHT 0x101
/* Modifier bits */
#define VTMOD_SHIFT 1u
#define VTMOD_CTRL  2u
#define VTMOD_ALT   4u
#define VTMOD_GUI   8u

/* Actions: 1..12 = "console N" (N may not exist), VT_ACT_PREV, VT_ACT_NEXT; 0 = not a
 * switch key (the driver handles it as usual). */
#define VT_ACT_PREV (-1)
#define VT_ACT_NEXT (-2)
int vt_key_action(int key, unsigned mods);
/* The console (0-based) an action selects when `active` (0-based) is shown and there are
 * n consoles; -1 if none (console N does not exist). */
int vt_action_target(int action, int active, int n);
#endif
