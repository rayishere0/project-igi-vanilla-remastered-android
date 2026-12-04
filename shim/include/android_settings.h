/* Android run-time settings, backed by igi.cfg (shim/src/android_settings.c).
 *
 * The same key=value file the Vita reads (shim/src/vita_settings.c), kept in
 * the app's storage next to the pc/ directory. The game reads it at start-up;
 * editing it needs no rebuild. Only the keys below are used on Android; the
 * in-game options screen for them is Phase 2 (the Vita menu pattern). */
#ifndef IGI_ANDROID_SETTINGS_H
#define IGI_ANDROID_SETTINGS_H

#include "pad_input.h"

/* The app's external storage directory (SDL_AndroidGetExternalStoragePath),
 * cached after the first call. The game data lives under it: pc/IGI.exe and
 * the .AFP files at its root. NULL before SDL is initialised. */
const char *android_storage_path(void);

/* Read <storage>/igi.cfg once. Safe to call again (a no-op after the first). */
void android_settings_init(void);

/* Raw value of a key in igi.cfg, or NULL. Used by main.c for the native /
 * terrain-exact settings (the same keys the Vita reads). */
const char *android_cfg_get(const char *key);

/* Touch: which half of the screen is the aim pad (PAD_TOUCH_DRAG: a drag
 * anywhere aims; PAD_TOUCH_SPLIT: right half aims, left half is a virtual
 * movement stick). igi.cfg touch_mode=drag|split, default drag. */
int android_settings_touch_mode(void);
/* Right-stick / touch-aim sensitivity multiplier. igi.cfg
 * stick_sensitivity=<float>, default 1.0. */
float android_settings_stick_sensitivity(void);
/* Whether the touchscreen drives the game at all. igi.cfg front_touch=0|1,
 * default 1. */
int android_settings_front_touch(void);
/* On-screen touch buttons (Phase 2; the visible buttons are drawn by the
 * game's own HUD, in-UI). igi.cfg onscreen_buttons=0|1, default 1 (on).
 * Design (Ray, 2026-12-04; reference image-18d6a48c.png): subtle white
 * only, thin outlines, semi-transparent, no padding/glass/glow -- top-left
 * hamburger, top-right "Map", left small white circular joystick + stance
 * icon, right large circular fire button (bullet icon) + aim + sprint +
 * bottom-right cluster. Do NOT use the Vita's rect+letter button look. */
int android_settings_onscreen_buttons(void);
/* Aspect framing. igi.cfg aspect=keep|fill, default keep: the game is 4:3,
 * so keep renders it pillarboxed (black bars on the sides) instead of
 * stretching it to the wide phone display. aspect=fill opts back into the
 * stretch. The renderer's Vita settings store defaults to fill and reads a
 * different igi.cfg path, so Android owns this key itself. */
int android_settings_aspect_keep(void);

#endif
