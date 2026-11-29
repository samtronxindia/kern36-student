/* Host unit test of the console switch keys (kernel/drivers/vtkeys.c). */
#include <stdio.h>
#include <kernel/vt.h>

static int pass, fail;
#define CHECK(c, n) do { if (c) pass++; else { fail++; printf("FAIL %s (line %d)\n", n, __LINE__); } } while (0)

int main(void) {
    const unsigned A = VTMOD_ALT, C = VTMOD_CTRL, S = VTMOD_SHIFT, G = VTMOD_GUI;
    /* Alt+Fn and Ctrl+Alt+Fn select console n */
    for (int f = 1; f <= 12; f++) {
        CHECK(vt_key_action(f, A) == f, "Alt+Fn");
        CHECK(vt_key_action(f, A | C) == f, "Ctrl+Alt+Fn");
        CHECK(vt_key_action(f, A | S) == f, "Shift does not matter");
        CHECK(vt_key_action(f, 0) == 0, "plain Fn is not a switch key");
        CHECK(vt_key_action(f, C) == 0, "Ctrl+Fn is not a switch key");
        CHECK(vt_key_action(f, A | G) == 0, "with a GUI (Command/Windows) key: no switch");
    }
    CHECK(vt_key_action(VTKEY_LEFT, A) == VT_ACT_PREV, "Alt+Left: previous");
    CHECK(vt_key_action(VTKEY_RIGHT, A) == VT_ACT_NEXT, "Alt+Right: next");
    CHECK(vt_key_action(VTKEY_LEFT, A | C) == VT_ACT_PREV, "Ctrl+Alt+Left: previous");
    CHECK(vt_key_action(VTKEY_RIGHT, 0) == 0, "plain Right stays an arrow");
    CHECK(vt_key_action(VTKEY_LEFT, C) == 0, "Ctrl+Left stays an arrow");
    CHECK(vt_key_action(0, A) == 0 && vt_key_action(13, A) == 0 && vt_key_action('a', A) == 0,
          "other keys with Alt are not switch keys");
    /* targets with 4 consoles */
    CHECK(vt_action_target(1, 2, 4) == 0, "console 1 from 3");
    CHECK(vt_action_target(4, 0, 4) == 3, "console 4");
    CHECK(vt_action_target(5, 0, 4) == -1, "no console 5");
    CHECK(vt_action_target(12, 0, 4) == -1, "no console 12");
    CHECK(vt_action_target(VT_ACT_NEXT, 0, 4) == 1, "next from 1 is 2");
    CHECK(vt_action_target(VT_ACT_NEXT, 3, 4) == 0, "next from 4 wraps to 1");
    CHECK(vt_action_target(VT_ACT_PREV, 0, 4) == 3, "previous from 1 wraps to 4");
    CHECK(vt_action_target(VT_ACT_PREV, 2, 4) == 1, "previous from 3 is 2");
    CHECK(vt_action_target(VT_ACT_NEXT, 9, 4) == 1, "bad active index treated as 1");
    CHECK(vt_action_target(1, 0, 0) == -1, "no consoles at all");
    int cur = 0;
    for (int i = 0; i < 8; i++) cur = vt_action_target(VT_ACT_NEXT, cur, 4);
    CHECK(cur == 0, "eight times next comes back");
    printf("vtkeys: %d passed, %d failed\n", pass, fail);
    return fail != 0;
}
