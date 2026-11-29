/* Which key presses switch virtual consoles (see <kernel/vt.h>). Pure code: the PS/2 and
 * USB keyboard drivers translate their scan codes / usages and modifier state into the
 * abstract keys and modifier bits used here, so both drivers switch on exactly the same
 * combinations. */
#include <kernel/vt.h>

int vt_key_action(int key, unsigned mods) {
    if (!(mods & VTMOD_ALT) || (mods & VTMOD_GUI)) return 0;
    if (key >= 1 && key <= 12) return key;          /* Alt+Fn and Ctrl+Alt+Fn */
    if (key == VTKEY_LEFT) return VT_ACT_PREV;
    if (key == VTKEY_RIGHT) return VT_ACT_NEXT;
    return 0;
}

int vt_action_target(int action, int active, int n) {
    if (n <= 0) return -1;
    if (active < 0 || active >= n) active = 0;
    if (action == VT_ACT_PREV) return (active + n - 1) % n;
    if (action == VT_ACT_NEXT) return (active + 1) % n;
    if (action >= 1 && action <= n) return action - 1;
    return -1;
}
