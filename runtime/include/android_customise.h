/* The "Customise Controls" mode (runtime/src/android_customise.c).
 *
 * The pause menu's "Customise Controls" entry (runtime/src/igi_menu_patch.c)
 * calls the Android_EnterCustomise script function, registered here the same
 * way as the Vita_* functions (runtime/src/vita_menu.c): a host thunk the
 * interpreter can call, registered with the game's registrar 0x4B8890 at
 * DefineGameOptions (0x402FF0). The thunk sets g_customise_mode = 1 and
 * returns a truthy value (1.0), so the entry's Click script can chain it
 * with && to MenuManager_PopScreen(TRUE) -- the VM's logical-and
 * short-circuits on a falsy left side, like the stock commit scripts.
 *
 * When g_customise_mode is 1, the touch layer (shim/src/platform_android.c
 * front_touch) enters its customise branch instead of the normal
 * gameplay/menu branch: the buttons are drawn over dimmed gameplay and the
 * finger drags them (move) or, after a ~0.6 s long-press, drags a resize
 * handle at the button's bottom-right corner (resize). The layout is saved
 * to <storage>/controls_layout.cfg by the touch layer, which also owns the
 * layout table and the load at startup. */

#ifndef ANDROID_CUSTOMISE_H
#define ANDROID_CUSTOMISE_H

#include <stdint.h>

struct Ctx;

/* Customise-controls mode: when 1, the touch layer enters its customise
 * branch (drag to move, long-press to resize) instead of the normal
 * gameplay/menu branch. Set by the Android_EnterCustomise script function
 * (pause menu), cleared by Done / Back in the touch layer. */
extern int g_customise_mode;

/* Registered from the hook on 0x402FF0 (runtime/src/igi_fixes.c), once the
 * executable has its config functions. Registers the Android_EnterCustomise
 * script function the pause menu's "Customise Controls" entry calls. */
void android_customise_probe(struct Ctx *c, uint32_t func, uint32_t sp);

#endif
