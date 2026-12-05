/* Android implementation of the platform layer (SDL2).
 *
 * SDL2's Android port owns the window, the OpenGL ES context, the audio
 * device, the activity lifecycle and the input (hardware keyboard, Bluetooth
 * / USB game controller, touchscreen, Bluetooth mouse). The game's fixed
 * function desktop GL runs on top of that context through gl4es (see
 * ANDROID_PLAN.md) -- the same role vitaGL plays on the Vita, so the
 * renderer (render_gl.c / render_backend.c) is unchanged.
 *
 * Controls in Phase 1 (no visible on-screen controls -- those are Phase 2,
 * drawn by the game's own HUD, in-UI):
 *   - Bluetooth / USB keyboard: the shared SDL scancode tables
 *     (platform_common.c), exactly like the desktop build.
 *   - Bluetooth / USB game controller (SDL_GameController): buttons and both
 *     sticks drive the pad controls (pad_input.h), the same mapping the Vita
 *     uses, so Options -> Controls bindings apply.
 *   - Touchscreen: a drag aims (relative mouse look) and a tap clicks in the
 *     menus; SPLIT mode (igi.cfg touch_mode=split) makes the left half a
 *     virtual movement stick and the right half the aim pad. The translation
 *     follows the Vita's front_touch logic (shim/src/platform_vita.c).
 *   - Bluetooth / USB mouse: relative motion and buttons, like the desktop.
 *
 * Phase 2 (on-screen touch buttons + Skip, below): the visible controls,
 * drawn by the game's own HUD (bk_buttons style 1) and hit-tested against
 * the same rects -- hamburger/menu, Map, joystick + stance, fire, aim,
 * sprint, and the bottom-right cluster (jump, reload, use, next weapon),
 * plus a Skip button top-right during cutscenes. When the buttons are on
 * (igi.cfg onscreen_buttons=, default 1), the joystick replaces the SPLIT
 * left-half stick and any finger not on a button aims (drag-to-look).
 *
 * Suspend / resume mirrors the Vita: on SDL_APP_WILLENTERBACKGROUND the
 * audio is paused and the game loop parks at the input checkpoint (no new
 * GPU work while backgrounded); on SDL_APP_DIDENTERFOREGROUND it resumes
 * where it was. */
#if defined(__ANDROID__)
#include "platform.h"
#include "android_customise.h"
#include "android_settings.h"
#include "android_startup.h"
#include "bench.h"
#include "igi_fixes.h"
#include "pad_input.h"
#include <GL/gl.h>
#include "render_backend.h"
#include "runtime.h"

#include <SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SDL_Window *window;
static SDL_GLContext gl;
static int mode_w = 640, mode_h = 480;
static int window_shown;
static int gl_ready;

/* ---- suspend / resume --------------------------------------------------- */

static _Atomic int g_suspended;   /* 1 while the app is backgrounded */

static void android_power_checkpoint(void)
{
    /* Park the game loop while suspended (no new GPU work is queued) and
     * keep pumping SDL events so the resume is seen. Mirrors the Vita's
     * vita_power_checkpoint. */
    while (atomic_load(&g_suspended)) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, 50)) {
            if (e.type == SDL_APP_DIDENTERFOREGROUND) {
                atomic_store(&g_suspended, 0);
                dsound_audio_pause(0);
                rt_log("android: resume -- continuing");
            } else if (e.type == SDL_APP_TERMINATING) {
                platform_shutdown();
                exit(0);
            }
        }
    }
}

/* ---- settings ----------------------------------------------------------- */

static int front_touch_on = 1;
static int touch_mode = PAD_TOUCH_DRAG;
static float stick_sensitivity = 1.0f;
/* Phase 2: the visible on-screen buttons (drawn by the game's own HUD).
 * On by default (igi.cfg onscreen_buttons=0 turns them off); the layout,
 * drawing (bk_buttons style 1) and hit-testing are the "on-screen touch
 * buttons + Skip" section below.
 *
 * TOUCH-CONTROL DESIGN (Ray, 2026-12-04; reference
 * workspace/user/media_library/image/image-18d6a48c.png -- IGI on a phone,
 * snowy mission). NOTHING fancy: subtle white only, no extra padding, no
 * heavy backgrounds, no glass, no glow, plain and simple, 1:1 with the
 * image. Layout (landscape): top-left a small hamburger/menu icon (thin
 * white outline); top-right plain white "Map" text; left side a small white
 * circular joystick (just a plain white circle) plus a small stance figure
 * icon; right side a large circular fire button with a bullet icon, a
 * crosshair/aim button, a running-man (sprint) icon, and a small
 * bottom-right cluster (jump etc.) -- all thin white outlines,
 * semi-transparent, minimal. Do NOT reuse the Vita's button look
 * (semi-transparent rounded rects with a one-letter label); the Android
 * controls use this reference style instead. Do not invent a different
 * control style. */
static int onscreen_buttons_on;

/* Custom touch layout (PR #9): load the saved button positions/sizes at
 * startup; defined in the on-screen-buttons section below. */
void android_customise_load_layout(void);

/* (Re-)read the settings and apply them to the input state. */
static void platform_android_apply_settings(void)
{
    android_settings_init();
    front_touch_on = android_settings_front_touch();
    touch_mode = android_settings_touch_mode();
    stick_sensitivity = android_settings_stick_sensitivity();
    onscreen_buttons_on = android_settings_onscreen_buttons();
    rt_log("android: touch %s, mode %s, stick sensitivity x%.2f, on-screen buttons %s",
           front_touch_on ? "on" : "off", touch_mode == PAD_TOUCH_SPLIT ? "split" : "drag",
           (double)stick_sensitivity, onscreen_buttons_on ? "on" : "off");
}

/* ---- window / GL -------------------------------------------------------- */

void platform_init(void)
{
    /* Touch is handled by the finger system (front_touch) directly. SDL's
     * default touch-to-mouse emulation would also turn every finger-down
     * into a synthetic left-mouse click -- which fires the gun in gameplay
     * -- and every drag into synthetic mouse motion, which double-counts
     * the look. A real Bluetooth/USB mouse still sends its own button and
     * motion events; only the touch synthesis is off. */
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER |
                 SDL_INIT_GAMECONTROLLER) != 0)
        rt_fatal(NULL, "SDL_Init: %s", SDL_GetError());
    platform_android_apply_settings();
    android_customise_load_layout();   /* custom touch layout, if one was saved */
    /* The first-run check (main.c already verified pc/IGI.exe exists before
     * the game loads); log where the game data lives so a missing-file report
     * names the path. */
    const char *root = android_storage_path();
    rt_log("android: game data at %s/pc", root ? root : "(unknown)");
}

void platform_create_window(int w, int h, const char *title)
{
    (void)title;
    if (window)
        return;
    /* Use Android's desktop mode rather than the current SDL display mode.
     * The latter can report the game's old 640x480 mode on Android, which
     * creates a 4:3 fullscreen surface and makes Android pillarbox the whole
     * activity on wide phones. */
    SDL_DisplayMode dm;
    if (SDL_GetDesktopDisplayMode(0, &dm) != 0) {
        dm.w = w;
        dm.h = h;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    window = SDL_CreateWindow("Project IGI", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, dm.w, dm.h,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window)
        rt_fatal(NULL, "SDL_CreateWindow: %s", SDL_GetError());
    int ww = 0, wh = 0, dw = 0, dh = 0;
    SDL_GetWindowSize(window, &ww, &wh);
    SDL_GL_GetDrawableSize(window, &dw, &dh);
    rt_log("android: desktop mode %dx%d, window %dx%d, drawable %dx%d", dm.w, dm.h, ww, wh, dw, dh);
    mode_w = w;
    mode_h = h;
}

void platform_show_window(int show)
{
    if (!window || show == window_shown)
        return;
    window_shown = show;
    if (show)
        SDL_ShowWindow(window);
    else
        SDL_HideWindow(window);
}

void platform_set_title(const char *title)
{
    if (window)
        SDL_SetWindowTitle(window, title);
}

void platform_set_video_mode(int w, int h)
{
    if (!window)
        platform_create_window(w, h, "Project IGI");
    if (w != mode_w || h != mode_h) {
        mode_w = w;
        mode_h = h;
    }
    if (!gl) {
        gl = SDL_GL_CreateContext(window);
        if (!gl)
            rt_fatal(NULL, "SDL_GL_CreateContext: %s", SDL_GetError());
        /* gl4es provides desktop GL on this GLES context; it initialises on
         * the first GL call, which happens after platform_gl_init makes the
         * context current on the render thread. */
        const char *vs = getenv("IGI_VSYNC");
        SDL_GL_SetSwapInterval(vs && vs[0] == '0' ? 0 : 1);
        gl_ready = 1;
        /* First video-mode set: the startup sequence (splash + intro video,
         * both skippable) runs here, before the game shows its menu. It
         * makes the context current, plays, then releases it, so the
         * render thread can take it over. Runs once (android_startup_run
         * is a no-op after the first call). */
        android_startup_run();
    }
    platform_show_window(1);
}

void platform_get_video_mode(int *w, int *h)
{
    *w = mode_w;
    *h = mode_h;
}

void platform_get_drawable_size(int *w, int *h)
{
    if (window)
        SDL_GL_GetDrawableSize(window, w, h);
    else {
        *w = mode_w;
        *h = mode_h;
    }
}

void platform_swap(void)
{
    if (window)
        SDL_GL_SwapWindow(window);
}

void platform_gl_init(void)
{
    if (window && gl && SDL_GL_MakeCurrent(window, gl) != 0)
        rt_fatal(NULL, "SDL_GL_MakeCurrent: %s", SDL_GetError());
}

void platform_gl_release(void)
{
    if (window)
        SDL_GL_MakeCurrent(window, NULL);
}

void platform_service_main(void)
{
    /* No main-thread servicing needed on Android (unlike macOS). */
}

void platform_shutdown(void)
{
    render_shutdown();
    SDL_Quit();
}

void platform_show_cursor(int show)
{
    /* PR #10 (Issue 2): the cursor is removed entirely on Android -- the
     * game may still ask to show it (its ShowCursor count), but the SDL
     * cursor is never enabled. The game's own cursor sprite is suppressed
     * in the render backend (rect_is_cursor_sprite); its POSITION is
     * still tracked for hit-testing and the D-pad highlight. */
    (void)show;
    SDL_ShowCursor(SDL_DISABLE);
}

static int mouse_capture_wanted;

void platform_capture_mouse(int on)
{
    mouse_capture_wanted = on;
    if (!window)
        return;
    /* Relative mouse mode (a Bluetooth / USB mouse); harmless on touch-only. */
    SDL_SetWindowGrab(window, on ? SDL_TRUE : SDL_FALSE);
    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
}

/* ---- mouse -------------------------------------------------------------- */

/* Drawable pixels -> the game's logical menu coordinates. The menu and
 * cursor are drawn in the centered 4:3 UI rect inside the phone's full
 * drawable, so use that same rect for hit tests and cursor seeking. */
static void to_game(int dx, int dy, int32_t *gx, int32_t *gy)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    int vx = 0, vy = 0, vw = dw, vh = dh;
    render_backend_viewport(&vx, &vy, &vw, &vh);
    /* The renderer tracks the complete Android drawable. If its viewport
     * has not been published yet, use that same full-surface rectangle. */
    if (vw <= 0 || vh <= 0) {
        vx = 0;
        vy = 0;
        vw = dw;
        vh = dh;
    }
    /* The 2D rect inside that viewport (GL coords, y up); to_game works in
     * drawable coords (y down), so its top edge is dh - (ry + rh). */
    int rx = vx, ry = vy, rw = vw, rh = vh;
    render_backend_2d_rect(vx, vy, vw, vh, &rx, &ry, &rw, &rh);
    if (rw <= 0 || rh <= 0) {
        rx = vx;
        ry = vy;
        rw = vw;
        rh = vh;
    }
    int ry_top = dh - (ry + rh);
    int x = (int)((int64_t)(dx - rx) * mode_w / rw);
    int y = (int)((int64_t)(dy - ry_top) * mode_h / rh);
    *gx = x < 0 ? 0 : x >= mode_w ? mode_w - 1 : x;
    *gy = y < 0 ? 0 : y >= mode_h ? mode_h - 1 : y;
}

static void post_mouse_move(void)
{
    user32_post_message(0x0200, 0, ((uint32_t)g_mouse.y << 16) | ((uint32_t)g_mouse.x & 0xFFFFu));
}

/* SDL mouse events use window coordinates, while finger events above are
 * normalized to the drawable. Convert mice to the same drawable space before
 * applying the viewport/UI transform (important on HiDPI Android). */
static void mouse_to_drawable(int wx, int wy, int *dx, int *dy)
{
    int ww = 0, wh = 0, dw = 0, dh = 0;
    if (window)
        SDL_GetWindowSize(window, &ww, &wh);
    platform_get_drawable_size(&dw, &dh);
    if (ww <= 0 || wh <= 0) {
        *dx = wx;
        *dy = wy;
        return;
    }
    *dx = (int)((int64_t)wx * dw / ww);
    *dy = (int)((int64_t)wy * dh / wh);
}

/* Relative mouse motion (looking), the cursor kept on the screen. */
static void mouse_motion(int32_t mx, int32_t my)
{
    if (!mx && !my)
        return;
    g_mouse.dx += mx;
    g_mouse.dy += my;
    g_mouse.x += mx;
    g_mouse.y += my;
    if (g_mouse.x < 0) g_mouse.x = 0;
    if (g_mouse.y < 0) g_mouse.y = 0;
    if (g_mouse.x >= mode_w) g_mouse.x = mode_w - 1;
    if (g_mouse.y >= mode_h) g_mouse.y = mode_h - 1;
    post_mouse_move();
}

/* ---- on-screen touch buttons + Skip ----------------------------------------
 * Ray's 1:1 design (ANDROID_PLAN.md §9; reference image-18d6a48c.png).
 * ONE overlay/button system for the gameplay controls and the Skip button:
 * the platform builds the layout (drawable pixels) from one table of
 * fractions, submits it once per presented frame with
 * render_onscreen_buttons (drawn over the HUD by the renderer, bk_buttons
 * style 1: thin white circle outlines + line icons, plain white text, no
 * fill, no background, no glow), and hit-tests the same rects in the touch
 * code. The startup sequence (splash + intro video) reuses this exact
 * system for its Skip button (same button, same drawing, same rect).
 *
 * The buttons press the same pad controls the pad uses, so Options ->
 * Controls bindings apply -- and they only work because the Android build
 * adds the pad keys as extra bindings (runtime/src/igi_controls.c
 * ensure_pad_bindings); without that the pad scheme is off on Android and
 * the buttons would do nothing. */

#define AND_UI_CUTSCENE 16u   /* igi_ui_state() while an in-engine cutscene plays */
#define DIK_ESCAPE 0x01u      /* DirectInput code for Escape (pad_input.c) */
#define DIK_LEFT 0xCBu       /* DirectInput code for Left Arrow (pad_input.c; PR #10 Issue 5) */
#define DIK_RIGHT 0xCDu      /* DirectInput code for Right Arrow (pad_input.c; PR #10 Issue 5) */

enum AndroidButtonId {
    AB_MENU, AB_MAP, AB_STICK, AB_GOGGLES, AB_FIRE, AB_AIM, AB_SPRINT, AB_JUMP, AB_RELOAD, AB_USE, AB_WEAPON,
    AB_SKIP,   /* cutscenes only (and the startup splash/video) */
    AB_COUNT
};
enum AndroidButtonKind { ABK_PAD, ABK_MOUSE, ABK_KEY, ABK_STICK };
typedef struct AndroidButtonDef {
    uint8_t icon;       /* AND_ICON_* (render_backend.h), 0 = text only */
    uint8_t pill;       /* text in a thin outline ("Skip"); 0 = bare text ("Map") */
    uint8_t ring;       /* draw the thin circle outline around the icon (0 = bare icon: hamburger, stance, joystick) */
    const char *text;   /* "Map", "Skip", or NULL for icon buttons */
    float cx, cy;       /* centre, fractions of drawable width / height */
    float d;            /* diameter, fraction of drawable height (0 = text-sized) */
    int kind;           /* ABK_PAD / ABK_MOUSE / ABK_KEY / ABK_STICK */
    PadControl control; /* ABK_PAD: the pad control this button presses */
    int mouse_button;   /* ABK_MOUSE: 1 = right button (aim) */
    uint8_t dik;        /* ABK_KEY: the DirectInput code (Escape) */
} AndroidButtonDef;
/* Layout (landscape, fractions of the drawable), measured 1:1 from the
 * reference image-94cd741d.png (the snowy-mission phone shot) by visual
 * grounding (game-screen bounds TL (33,189) BR (967,944) in 0-1000 space;
 * centre fraction = (x-33)/934, (y-189)/755; diameters from the measured
 * bounding boxes, width-based, as a fraction of drawable height).
 * Hamburger top-left (bare lines, no ring); "Map" top-right (bare text);
 * bottom-left a small white-circle joystick near the bottom edge; the
 * goggles button sits on the right edge at mid-height, between Map and
 * Use; right side a
 * LARGE fire circle (diagonal bullet) with the aim crosshair above it and
 * the door/use icon above that on the right edge at mid-height, and the
 * jump figure below the aim; a small bottom-right cluster along the very
 * bottom edge (next weapon, reload, sprint). Fire is the largest button;
 * the joystick is a small plain filled circle. Skip shares Map's top-right
 * spot but never shows at the same time. (Sprint/jump resolved by a second
 * grounding pass: jump is the mid-right figure below aim, NOT in the bottom
 * row; the bottom row is weapon, reload, sprint.)
 *
 * The table is MUTABLE (not const): the custom touch layout
 * (<storage>/controls_layout.cfg, PR #9) overrides cx/cy/d at startup, and
 * customise mode edits the entries in place. It is initialised with the PR
 * #6 1:1 defaults, which are the fallback for any button missing from the
 * file. android_buttons_layout() reads this table, so an override changes
 * the layout, hit-testing and drawing all at once. */
static AndroidButtonDef android_buttons[AB_COUNT] = {
    { AND_ICON_HAMBURGER, 0, 0, NULL,   0.030f, 0.061f, 0.050f, ABK_KEY,   0,              0, DIK_ESCAPE },   /* menu */
    { AND_ICON_NONE,      0, 0, "Map",  0.927f, 0.073f, 0.0f,   ABK_PAD,   PAD_DPAD_RIGHT, 0, 0 },          /* map */
    { AND_ICON_STICK,     0, 0, NULL,   0.139f, 0.877f, 0.063f, ABK_STICK, 0,              0, 0 },          /* joystick */
    { AND_ICON_GOGGLES,   0, 1, NULL,   0.958f, 0.375f, 0.080f, ABK_PAD,   PAD_DPAD_UP,    0, 0 },          /* goggles (binoculars; PR #8, replaces stance) */
    { AND_ICON_BULLET,    0, 1, NULL,   0.867f, 0.758f, 0.133f, ABK_PAD,   PAD_R,          0, 0 },          /* fire */
    { AND_ICON_CROSSHAIR, 0, 1, NULL,   0.961f, 0.645f, 0.093f, ABK_PAD,   PAD_REAR_UP,  0, 0 },          /* aim (PR #11: ZoomIn via PAD_REAR_UP, not right mouse -- right mouse is NextWeapon in the game's own bindings, log-proven) */
    { AND_ICON_RUN,       0, 1, NULL,   0.920f, 0.947f, 0.085f, ABK_PAD,   PAD_DPAD_DOWN,  0, 0 },          /* sprint */
    { AND_ICON_JUMP,      0, 1, NULL,   0.970f, 0.795f, 0.079f, ABK_PAD,   PAD_CROSS,      0, 0 },          /* jump */
    { AND_ICON_RELOAD,    0, 1, NULL,   0.855f, 0.948f, 0.079f, ABK_PAD,   PAD_SQUARE,     0, 0 },          /* reload */
    { AND_ICON_USE,       0, 1, NULL,   0.962f, 0.493f, 0.086f, ABK_PAD,   PAD_CIRCLE,     0, 0 },          /* use */
    { AND_ICON_WEAPON,    0, 1, NULL,   0.798f, 0.947f, 0.079f, ABK_PAD,   PAD_TRIANGLE,   0, 0 },          /* weapon */
    { AND_ICON_NONE,      1, 0, "Skip", 0.927f, 0.073f, 0.0f,   ABK_KEY,   0,              0, DIK_ESCAPE },   /* skip */
};

typedef struct AndroidButtonRect {
    float x, y, w, h;   /* drawable pixels (hit rect; also what bk_buttons draws) */
    float cx, cy;       /* centre, drawable pixels */
} AndroidButtonRect;
static AndroidButtonRect android_rects[AB_COUNT];
static uint8_t android_btn_held[AB_COUNT];
static int android_stick_finger = -1;          /* finger id driving the joystick */
static float android_stick_kx, android_stick_ky;   /* joystick knob offset from centre, px */

/* Fill android_rects from the table for the current drawable. Cheap; called
 * once per frame and once per input pump so the two always agree. */
static void android_buttons_layout(void)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    if (dw <= 0 || dh <= 0) {
        dw = 640;
        dh = 480;
    }
    float px = (float)dh / 181.0f;   /* same glyph scale as bk_buttons */
    for (int i = 0; i < AB_COUNT; i++) {
        const AndroidButtonDef *d = &android_buttons[i];
        float cx = d->cx * (float)dw, cy = d->cy * (float)dh;
        float w, h;
        if (d->d > 0.0f) {
            w = h = d->d * (float)dh;
        } else {
            /* Text button: the rect is the text plus padding (the hit area;
             * the text is centred in it, the pill outline follows the rect). */
            float tw = ((float)strlen(d->text) * 4.0f - 1.0f) * px;
            float pad = (d->pill ? 2.5f : 2.0f) * px;
            w = tw + 2.0f * pad;
            h = 5.0f * px + 2.0f * pad;
        }
        android_rects[i].x = cx - w * 0.5f;
        android_rects[i].y = cy - h * 0.5f;
        android_rects[i].w = w;
        android_rects[i].h = h;
        android_rects[i].cx = cx;
        android_rects[i].cy = cy;
    }
}

/* 1 when this button is in the currently visible set. The single source of
 * truth, used by both the drawing and the hit-testing, so a button can never
 * be drawn but untappable or tappable but invisible. Skip and Map share the
 * top-right spot but never show together. */
static int android_button_visible(int id)
{
    if (igi_ui_state() == AND_UI_CUTSCENE)
        return id == AB_SKIP;
    if (igi_computer_active())
        return id == AB_MAP;
    if (pad_in_gameplay())
        return id != AB_SKIP;
    return 0;
}

/* The visible button a drawable point is inside, or -1. PR #9: nearest
 * centre, not first match in enum order -- when two buttons are close, a
 * tap near the boundary must land on the button the finger is actually on,
 * not the earlier-enum one whose padded rect also contains the point. */
static int android_button_hit(float x, float y)
{
    int best = -1;
    float best_d2 = 1e30f;
    for (int i = 0; i < AB_COUNT; i++) {
        if (!android_button_visible(i))
            continue;
        const AndroidButtonRect *r = &android_rects[i];
        float padx = r->w * 0.10f, pady = r->h * 0.10f;
        if (x < r->x - padx || x >= r->x + r->w + padx ||
            y < r->y - pady || y >= r->y + r->h + pady)
            continue;
        float dx = x - (r->x + r->w * 0.5f), dy = y - (r->y + r->h * 0.5f);
        float d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            best_d2 = d2;
            best = i;
        }
    }
    return best;
}

/* Press or release a button (edge-triggered: only on change), driving its
 * action. Stance presses Crouch (PAD_L), which the game cycles
 * stand -> crouch -> prone. Sprint presses ToggleWalkRun (PAD_DPAD_DOWN);
 * the game toggles walk/run on the press, so each tap flips it. Aim holds
 * ZoomIn (PAD_REAR_UP, IGI_VK_REAR_UP -- PR #11: raw right mouse is
 * NextWeapon in the game's own bindings, so it switched the gun). Menu and
 * Skip press Escape (the pause menu in
 * gameplay, the cutscene skip in a cutscene). */
static void android_button_set(int id, int down)
{
    if (id < 0 || id >= AB_COUNT || android_btn_held[id] == (uint8_t)down)
        return;
    android_btn_held[id] = (uint8_t)down;
    const AndroidButtonDef *d = &android_buttons[id];
    switch (d->kind) {
    case ABK_PAD:
        pad_control(d->control, down);
        break;
    case ABK_MOUSE:
        pad_mouse_button(d->mouse_button, down);
        break;
    case ABK_KEY:
        pad_key(d->dik, down);
        break;
    default:   /* ABK_STICK: no press action; the deflection drives movement */
        break;
    }
}

/* Let go of every button (mode change, or the game leaving gameplay). */
static void android_buttons_release_all(void)
{
    for (int i = 0; i < AB_COUNT; i++)
        android_button_set(i, 0);
    android_stick_finger = -1;
    android_stick_kx = android_stick_ky = 0.0f;
}

/* Fill one ButtonsCmd entry from the table + layout + held state. */
static void android_button_to_cmd(int id, OnscreenButton *b)
{
    const AndroidButtonDef *d = &android_buttons[id];
    const AndroidButtonRect *r = &android_rects[id];
    memset(b, 0, sizeof(*b));
    b->x = r->x;
    b->y = r->y;
    b->w = r->w;
    b->h = r->h;
    b->pressed = android_btn_held[id];
    b->style = 1;
    b->icon = d->icon;
    b->pill = d->pill;
    b->ring = d->ring;
    if (d->text)
        strncpy(b->text, d->text, sizeof(b->text) - 1);
    if (id == AB_STICK) {
        b->kx = android_stick_kx;
        b->ky = android_stick_ky;
    }
}

/* The Skip button's rect, for the startup sequence (splash + intro video),
 * which hit-tests the same button before the game loop runs. */
void android_skip_button_rect(float *x, float *y, float *w, float *h)
{
    android_buttons_layout();
    *x = android_rects[AB_SKIP].x;
    *y = android_rects[AB_SKIP].y;
    *w = android_rects[AB_SKIP].w;
    *h = android_rects[AB_SKIP].h;
}

/* Fill a ButtonsCmd with just the Skip button (pressed = held), for the
 * startup sequence's own drawing. The in-game cutscene Skip uses the same
 * button through platform_android_draw_overlays below. */
void android_skip_buttons_cmd(ButtonsCmd *c, int pressed)
{
    android_buttons_layout();
    memset(c, 0, sizeof(*c));
    android_button_to_cmd(AB_SKIP, &c->b[0]);
    c->b[0].pressed = pressed ? 1 : 0;
    c->n = 1;
}

/* ---- Customise Controls (PR #9) ------------------------------------------
 * The pause menu's "Customise Controls" entry sets g_customise_mode (via the
 * Android_EnterCustomise script function, runtime/src/android_customise.c);
 * front_touch() then enters this branch instead of the normal gameplay/menu
 * branch. The buttons are drawn over dimmed gameplay; dragging a button
 * moves it; a ~0.6 s long-press on a button shows a resize handle at its
 * bottom-right corner, and dragging (outward from the button) resizes it.
 * The joystick can be moved and resized the same way. While in customise
 * mode the buttons do NOT trigger game actions. The layout is saved to
 * <storage>/controls_layout.cfg on Done / Back / drag-end, and loaded at
 * startup (overriding the PR #6 1:1 defaults). */

/* Short names for the layout file (one line per button: "FIRE 0.867 0.758
 * 0.133"). AB_SKIP is not customisable (fixed top-right, cutscenes only). */
static const char *android_button_file_name(int id)
{
    switch (id) {
    case AB_MENU: return "MENU";
    case AB_MAP: return "MAP";
    case AB_STICK: return "STICK";
    case AB_GOGGLES: return "GOGGLES";
    case AB_FIRE: return "FIRE";
    case AB_AIM: return "AIM";
    case AB_SPRINT: return "SPRINT";
    case AB_JUMP: return "JUMP";
    case AB_RELOAD: return "RELOAD";
    case AB_USE: return "USE";
    case AB_WEAPON: return "WEAPON";
    default: return NULL;
    }
}

static int android_button_file_id(const char *name)
{
    for (int i = 0; i < AB_COUNT; i++) {
        const char *n = android_button_file_name(i);
        if (n && strcmp(n, name) == 0)
            return i;
    }
    return -1;
}

/* Load the saved layout at startup, overriding the PR #6 1:1 defaults in
 * android_buttons[]. A missing file (or a missing button in it) leaves that
 * button at its default. Values are clamped so a corrupt file cannot place
 * buttons off-screen. */
void android_customise_load_layout(void)
{
    const char *path = android_controls_path();
    if (!path)
        return;
    FILE *f = fopen(path, "r");
    if (!f)
        return;   /* no saved layout: the PR #6 defaults stand */
    int loaded = 0;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char name[32];
        float cx, cy, d;
        if (sscanf(line, "%31s %f %f %f", name, &cx, &cy, &d) != 4)
            continue;
        int id = android_button_file_id(name);
        if (id < 0)
            continue;
        if (cx < 0.0f) cx = 0.0f; else if (cx > 1.0f) cx = 1.0f;
        if (cy < 0.0f) cy = 0.0f; else if (cy > 1.0f) cy = 1.0f;
        if (d < 0.04f) d = 0.04f; else if (d > 0.20f) d = 0.20f;
        android_buttons[id].cx = cx;
        android_buttons[id].cy = cy;
        android_buttons[id].d = d;
        loaded++;
    }
    fclose(f);
    if (loaded > 0)
        rt_log("android: custom controls layout loaded (%d buttons) from %s", loaded, path);
}

/* Write the current layout (all customisable buttons) to the file. */
static void android_customise_save_layout(void)
{
    const char *path = android_controls_path();
    if (!path)
        return;
    FILE *f = fopen(path, "w");
    if (!f) {
        rt_log("android: cannot save controls layout to %s", path);
        return;
    }
    for (int i = 0; i < AB_COUNT; i++) {
        const char *name = android_button_file_name(i);
        if (!name)
            continue;
        fprintf(f, "%s %.3f %.3f %.3f\n", name, (double)android_buttons[i].cx,
                (double)android_buttons[i].cy, (double)android_buttons[i].d);
    }
    fclose(f);
    rt_log("android: custom controls layout saved to %s", path);
}

#define CUSTOMISE_LONG_PRESS_MS 600u   /* hold ~0.6 s to enter resize mode */
#define CUSTOMISE_DRAG_PX 12.0f        /* move past this to count as a drag */
static SDL_FingerID customise_finger = (SDL_FingerID)-1;  /* finger on a button */
static int customise_finger_button = -1;
static uint32_t customise_finger_down_ms;
static float customise_finger_down_x, customise_finger_down_y;
static int customise_dragging;    /* finger is dragging the button (move) */
static int customise_resizing;    /* finger is dragging to resize */
static SDL_FingerID customise_done_finger = (SDL_FingerID)-1;
static AndroidButtonRect customise_done_rect;    /* "Done" pill, top-centre */
static AndroidButtonRect customise_hint_rect;    /* hint text, below Done */

/* Rects for the Done pill, the hint, and (while resizing) the handle. The
 * Done pill is top-centre (0.5, 0.06); the hint sits below it (0.5, 0.13).
 * The handle is a small ring at the resizing button's bottom-right corner. */
static void android_customise_layout(void)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    if (dw <= 0 || dh <= 0) {
        dw = 640;
        dh = 480;
    }
    float px = (float)dh / 181.0f;   /* same glyph scale as bk_buttons */
    /* "Done": 4 glyphs wide (btn_text_w = 4*4*px - px) plus a thin pad. */
    float tw = 4.0f * 4.0f * px - px;
    float w = tw + 2.0f * px, h = 5.0f * px + 2.0f * px;
    customise_done_rect.w = w;
    customise_done_rect.h = h;
    customise_done_rect.x = 0.5f * (float)dw - w * 0.5f;
    customise_done_rect.y = 0.06f * (float)dh - h * 0.5f;
    customise_done_rect.cx = 0.5f * (float)dw;
    customise_done_rect.cy = 0.06f * (float)dh;
    /* Hint: "Drag to move. Hold to resize" (29 glyphs). Plain text, no pill. */
    float hw = 29.0f * 4.0f * px - px;
    customise_hint_rect.w = hw;
    customise_hint_rect.h = 5.0f * px;
    customise_hint_rect.x = 0.5f * (float)dw - hw * 0.5f;
    customise_hint_rect.y = 0.13f * (float)dh - 2.5f * px;
    customise_hint_rect.cx = 0.5f * (float)dw;
    customise_hint_rect.cy = 0.13f * (float)dh;
}

/* Nearest-centre hit test over the 11 customisable buttons, ignoring the
 * game's menu/gameplay state (in customise mode the buttons are always
 * shown, even on the frame the pause menu is still popping). */
static int android_customise_hit(float x, float y)
{
    int best = -1;
    float best_d2 = 1e30f;
    for (int i = 0; i < AB_COUNT; i++) {
        if (i == AB_SKIP)
            continue;
        const AndroidButtonRect *r = &android_rects[i];
        float padx = r->w * 0.10f, pady = r->h * 0.10f;
        if (x < r->x - padx || x >= r->x + r->w + padx ||
            y < r->y - pady || y >= r->y + r->h + pady)
            continue;
        float dx = x - (r->x + r->w * 0.5f), dy = y - (r->y + r->h * 0.5f);
        float d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            best_d2 = d2;
            best = i;
        }
    }
    return best;
}

#define TAP_CLICK_HOLD 8         /* keep the synthesized click down for several polls */
#define STICK_RADIUS_FRAC 0.094f /* drawable width for full stick deflection */
#define STICK_DEADZONE_FRAC 0.038f

typedef struct AndroidFinger {
    SDL_FingerID id;
    float x, y;      /* drawable pixels */
    float down_x, down_y;
    int active;
    int released;    /* keep a same-poll tap visible for one input frame */
} AndroidFinger;

#define MAX_FINGERS 8
static AndroidFinger fingers[MAX_FINGERS];
static int touch_menu_tap_pending, touch_menu_tap_x, touch_menu_tap_y;
static int touch_skip_release_click;

typedef struct TouchReport {
    int n;
    struct {
        SDL_FingerID id;
        int x, y;    /* drawable pixels */
        int released;
    } r[MAX_FINGERS];
} TouchReport;

/* Exit customise mode: save the layout, clear the flag, and re-open the
 * pause menu (the entry popped it). The pause menu opens on an Escape tap
 * in gameplay, so queue one -- platform_push_key is the same mechanism real
 * keyboard input uses (handle_key_event), so the game sees a real Escape
 * tap. Save on ANY exit (Done or Back) so work is not lost. */
static void android_customise_exit(void)
{
    if (!g_customise_mode)
        return;
    android_customise_save_layout();
    customise_finger = (SDL_FingerID)-1;
    customise_finger_button = -1;
    customise_dragging = 0;
    customise_resizing = 0;
    customise_done_finger = (SDL_FingerID)-1;
    g_customise_mode = 0;
    android_buttons_release_all();
    platform_push_key(DIK_ESCAPE, 1);
    platform_push_key(DIK_ESCAPE, 0);
    rt_log("android: customise controls mode off (layout saved)");
}

/* Customise-mode touch (called from front_touch when g_customise_mode is 1,
 * instead of the normal gameplay/menu branch). One finger at a time moves or
 * resizes a button; the Done button exits. No game actions are triggered. */
static void front_customise_touch(const TouchReport *t)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    if (dw <= 0 || dh <= 0) {
        dw = 640;
        dh = 480;
    }
    android_buttons_layout();
    android_customise_layout();
    uint32_t now = SDL_GetTicks();

    /* The drag/resize finger, recognised by id (roles are decided once, at
     * finger-down, like the gameplay roles in front_gameplay_touch). */
    int drag_idx = -1, done_idx = -1;
    for (int i = 0; i < t->n; i++) {
        if (customise_finger != (SDL_FingerID)-1 && t->r[i].id == customise_finger)
            drag_idx = i;
        if (customise_done_finger != (SDL_FingerID)-1 && t->r[i].id == customise_done_finger)
            done_idx = i;
    }
    if (customise_finger != (SDL_FingerID)-1) {
        if (drag_idx < 0 || t->r[drag_idx].released) {
            /* Finger lifted: keep the new position/size, save on drag-end. */
            if (customise_dragging || customise_resizing)
                android_customise_save_layout();
            customise_finger = (SDL_FingerID)-1;
            customise_finger_button = -1;
            customise_dragging = 0;
            customise_resizing = 0;
        } else {
            float fx = (float)t->r[drag_idx].x, fy = (float)t->r[drag_idx].y;
            float moved = fabsf(fx - customise_finger_down_x) + fabsf(fy - customise_finger_down_y);
            AndroidButtonDef *d = &android_buttons[customise_finger_button];
            if (customise_resizing) {
                /* Resizing: the button's diameter follows the
                 * centre-to-finger distance (dragging the handle outward
                 * grows it, inward shrinks it), clamped to 0.04..0.20. */
                float cx = d->cx * (float)dw, cy = d->cy * (float)dh;
                float dist = sqrtf((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
                float nd = 2.0f * dist / (float)dh;
                if (nd < 0.04f) nd = 0.04f;
                if (nd > 0.20f) nd = 0.20f;
                d->d = nd;
            } else if (customise_dragging) {
                /* Moving: the button's centre follows the finger. */
                float ncx = fx / (float)dw, ncy = fy / (float)dh;
                if (ncx < 0.0f) ncx = 0.0f; else if (ncx > 1.0f) ncx = 1.0f;
                if (ncy < 0.0f) ncy = 0.0f; else if (ncy > 1.0f) ncy = 1.0f;
                d->cx = ncx;
                d->cy = ncy;
            } else if (moved > CUSTOMISE_DRAG_PX) {
                customise_dragging = 1;   /* past the tap slop: a drag */
            } else if (now - customise_finger_down_ms >= CUSTOMISE_LONG_PRESS_MS) {
                /* Held ~0.6 s without moving: resize mode (the handle
                 * appears at the button's bottom-right corner). */
                customise_resizing = 1;
                rt_log("android: customise resize on button %d", customise_finger_button);
            }
        }
    }
    /* The Done finger: release on Done exits; a drag off it cancels. */
    if (customise_done_finger != (SDL_FingerID)-1) {
        if (done_idx < 0 || t->r[done_idx].released) {
            int over = done_idx >= 0 &&
                (float)t->r[done_idx].x >= customise_done_rect.x &&
                (float)t->r[done_idx].x < customise_done_rect.x + customise_done_rect.w &&
                (float)t->r[done_idx].y >= customise_done_rect.y &&
                (float)t->r[done_idx].y < customise_done_rect.y + customise_done_rect.h;
            customise_done_finger = (SDL_FingerID)-1;
            if (over)
                android_customise_exit();
        }
    }
    /* New fingers: Done first, then a button. Only one drag finger at a
     * time; extra fingers are ignored. */
    for (int i = 0; i < t->n; i++) {
        if (t->r[i].released)
            continue;
        SDL_FingerID id = t->r[i].id;
        if ((customise_finger != (SDL_FingerID)-1 && id == customise_finger) ||
            (customise_done_finger != (SDL_FingerID)-1 && id == customise_done_finger))
            continue;
        float fx = (float)t->r[i].x, fy = (float)t->r[i].y;
        if (fx >= customise_done_rect.x && fx < customise_done_rect.x + customise_done_rect.w &&
            fy >= customise_done_rect.y && fy < customise_done_rect.y + customise_done_rect.h) {
            customise_done_finger = id;
            continue;
        }
        if (customise_finger == (SDL_FingerID)-1) {
            int hit = android_customise_hit(fx, fy);
            if (hit >= 0) {
                customise_finger = id;
                customise_finger_button = hit;
                customise_finger_down_ms = now;
                customise_finger_down_x = fx;
                customise_finger_down_y = fy;
                customise_dragging = 0;
                customise_resizing = 0;
            }
        }
    }
}

/* Called once per presented frame (render_gl.c, next to the Vita's hook):
 * submit this frame's buttons to the renderer. Skip only during a cutscene,
 * Map only while the map computer is up (so it can be tapped to close it),
 * the full set in gameplay, nothing in the menus. */
void platform_android_draw_overlays(void)
{
    if (!onscreen_buttons_on)
        return;
    android_buttons_layout();
    ButtonsCmd c;
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < AB_COUNT && c.n < BUTTONS_MAX; i++) {
        if (!android_button_visible(i))
            continue;
        android_button_to_cmd(i, &c.b[c.n]);
        c.n++;
    }
    if (c.n > 0)
        render_onscreen_buttons(&c);
    /* Customise mode: the Done pill, the hint, and (while resizing) the
     * handle at the resizing button's bottom-right corner, in a second
     * ButtonsCmd. The 11 gameplay buttons above are already submitted (the
     * game is in gameplay with the pause menu popped, so they are visible);
     * this adds the customise chrome on top. */
    if (g_customise_mode) {
        android_customise_layout();
        ButtonsCmd d;
        memset(&d, 0, sizeof(d));
        OnscreenButton *b = &d.b[d.n++];
        memset(b, 0, sizeof(*b));
        b->x = customise_done_rect.x;
        b->y = customise_done_rect.y;
        b->w = customise_done_rect.w;
        b->h = customise_done_rect.h;
        b->style = 1;
        b->pill = 1;
        b->pressed = customise_done_finger != (SDL_FingerID)-1;
        strncpy(b->text, "Done", sizeof(b->text) - 1);
        b = &d.b[d.n++];
        memset(b, 0, sizeof(*b));
        b->x = customise_hint_rect.x;
        b->y = customise_hint_rect.y;
        b->w = customise_hint_rect.w;
        b->h = customise_hint_rect.h;
        b->style = 1;
        strncpy(b->text, "Drag to move. Hold to resize", sizeof(b->text) - 1);
        if (customise_resizing && customise_finger_button >= 0) {
            const AndroidButtonRect *r = &android_rects[customise_finger_button];
            int dw2, dh2;
            platform_get_drawable_size(&dw2, &dh2);
            if (dh2 <= 0)
                dh2 = 480;
            float hs = 0.030f * (float)dh2;
            b = &d.b[d.n++];
            memset(b, 0, sizeof(*b));
            b->x = r->x + r->w - hs * 0.5f;
            b->y = r->y + r->h - hs * 0.5f;
            b->w = hs;
            b->h = hs;
            b->style = 1;
            b->ring = 1;
        }
        if (d.n > 0)
            render_onscreen_buttons(&d);
    }
}

/* ---- touchscreen -------------------------------------------------------- */
/* Modelled on the Vita's front_touch (shim/src/platform_vita.c): the same
 * modes and the same pad_input API, driven by SDL finger events instead of
 * the Vita's touch panels. SDL gives normalised coordinates (0..1); they are
 * scaled to drawable pixels when the finger is recorded, so everything below
 * works in drawable pixels like the Vita's panel units.
 *
 * Menus / map computer: the first finger only; the cursor is snapped to the
 * touch point once, then follows real movement; a short, still touch clicks
 * on release. Gameplay: a drag aims (relative motion, the finger that drives
 * the view keeps it); SPLIT mode makes the left half a virtual movement
 * stick anchored where it landed. No visible on-screen buttons in Phase 1
 * (onscreen_buttons_on is always 0; Phase 2 draws them via the game's HUD). */

/* Sizes as fractions of the drawable, so the feel is the same on any screen
 * (the Vita's constants are for its 960x544 drawable: TAP_MOVE 24 panel
 * units on a 1920 panel, STICK_RADIUS 90 px). */
#define TAP_MOVE_FRAC 0.05f      /* tolerate normal finger movement on a tap */
#define TAP_FRAMES 60            /* accept a press lasting up to about a second */
static void touch_report_build(TouchReport *t)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    (void)dh;
    t->n = 0;
    for (int i = 0; i < MAX_FINGERS; i++) {
        if (!fingers[i].active)
            continue;
        t->r[t->n].id = fingers[i].id;
        t->r[t->n].x = (int)fingers[i].x;
        t->r[t->n].y = (int)fingers[i].y;
        t->r[t->n].released = fingers[i].released;
        t->n++;
    }
}

static void touch_finger_down(SDL_FingerID id, float nx, float ny)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    for (int i = 0; i < MAX_FINGERS; i++) {
        if (fingers[i].active && fingers[i].id == id) {
            fingers[i].x = nx * dw;
            fingers[i].y = ny * dh;
            if (fingers[i].released) {
                fingers[i].down_x = fingers[i].x;
                fingers[i].down_y = fingers[i].y;
            }
            fingers[i].released = 0;
            return;
        }
    }
    for (int i = 0; i < MAX_FINGERS; i++) {
        if (!fingers[i].active) {
            fingers[i].active = 1;
            fingers[i].id = id;
            fingers[i].x = nx * dw;
            fingers[i].y = ny * dh;
            fingers[i].down_x = fingers[i].x;
            fingers[i].down_y = fingers[i].y;
            fingers[i].released = 0;
            return;
        }
    }
}

static void touch_finger_up(SDL_FingerID id)
{
    for (int i = 0; i < MAX_FINGERS; i++)
        if (fingers[i].active && fingers[i].id == id) {
            /* SDL can deliver DOWN and UP in the same event-pump iteration.
             * Keep the final point for front_touch() so a quick menu tap is
             * not lost just because the game loop did not poll between them. */
            int dw, dh;
            int32_t cx, cy;
            platform_get_drawable_size(&dw, &dh);
            float moved = fabsf(fingers[i].x - fingers[i].down_x) + fabsf(fingers[i].y - fingers[i].down_y);
            if (moved <= fmaxf(8.0f, TAP_MOVE_FRAC * dw) && igi_menu_cursor(&cx, &cy)) {
                touch_menu_tap_pending = 1;
                touch_menu_tap_x = (int)fingers[i].x;
                touch_menu_tap_y = (int)fingers[i].y;
            }
            fingers[i].released = 1;
            return;
        }
}

/* Aim scale: a drag across the full width gives about 960 mouse counts
 * (the Vita's TOUCH_LOOK_SCALE 0.5 over its 1920-wide panel), so the look
 * speed feels the same on any screen. */
static float touch_look_scale(void)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    return dw > 0 ? 960.0f / (float)dw : 0.4f;
}

enum FrontMode { FRONT_LOOK, FRONT_MENU, FRONT_COMPUTER };

static int tap_click;   /* > 0: a tap click is held, released after this many polls */
static int menu_active, menu_clicking, menu_last_x, menu_last_y, menu_origin_x, menu_origin_y;
static int menu_moved, menu_frames;
static float menu_acc_x, menu_acc_y;
/* PR #10 (Issue 2): raw touches. A MENU tap directly activates the widget
 * under it (menu_tap_activate) and never steers the cursor -- there is no
 * cursor to steer (it is removed). menu_click_pending / menu_seek_step are
 * the MAP COMPUTER's only: the computer is a relative trackpad, so a tap
 * there still converges the cursor on the point and clicks on arrival.
 * menu_click_x/y is that pending point, in game coords. */
static int menu_click_pending;
static int menu_click_x, menu_click_y;
static int menu_click_wait;
/* A seek step is posted and the cursor has not yet visibly moved from it. */
static int menu_seek_posted;
static int32_t menu_seek_from_x, menu_seek_from_y;
/* PR #10 (Issue 5): an arrow key pressed by a tap on a value widget
 * (ListBox/ToggleBox) is held for a couple of polls before release, so
 * the game's once-per-frame input poll sees it down. A press+release in
 * one frame would be missed (pad_key is reference-counted and the game
 * reads g_key_state once per frame). */
static int arrow_key_held;
static int arrow_key_frames;

static void front_menu_reset(void)
{
    if (menu_clicking)
        pad_mouse_button(0, 0);
    menu_active = menu_clicking = menu_moved = menu_frames = 0;
    menu_acc_x = menu_acc_y = 0.0f;
    menu_click_pending = menu_click_wait = 0;
    menu_seek_posted = 0;
}

/* One closed-loop step steering the menu cursor toward (gx, gy) in game
 * coords. Like pad_input.c menu_seek: post about half the gap (the menu
 * scales the motion it reads, so a single full delta undershoots), and
 * re-read the game's own cursor each poll so the correction converges.
 * Returns 1 when the cursor is on the goal (within a couple of pixels). */
static int menu_seek_step(int32_t gx, int32_t gy)
{
    int32_t cx, cy;
    if (!igi_menu_cursor(&cx, &cy)) {
        cx = g_mouse.x;
        cy = g_mouse.y;
    }
    /* Wait until the last step's motion has actually moved the cursor
     * before posting the next one. The menu scales the motion it reads
     * and reads it a frame after it moves, so posting again too early
     * stacks deltas and the cursor shoots past the target -- PR #5's
     * seek posted every poll, which is why taps still landed off-target
     * even once the target point was right. The correction is measured
     * against the game's OWN cursor, not the effective position (cursor
     * + pending delta): a posted delta does not move the cursor by that
     * much, so the prediction was wrong. This is the same rule
     * pad_input.c menu_seek follows for the D-pad. */
    if (menu_seek_posted) {
        if (g_mouse.dx || g_mouse.dy || (cx == menu_seek_from_x && cy == menu_seek_from_y))
            return 0;   /* still in flight */
        menu_seek_posted = 0;
    }
    int32_t ex = gx - cx, ey = gy - cy;
    if ((ex < 0 ? -ex : ex) <= 2 && (ey < 0 ? -ey : ey) <= 2)
        return 1;
    int32_t dx = ex / 2, dy = ey / 2;
    if (dx == 0)
        dx = ex;   /* close the last pixel or two */
    if (dy == 0)
        dy = ey;
    g_mouse.dx += dx;
    g_mouse.dy += dy;
    g_mouse.x = cx + dx;
    g_mouse.y = cy + dy;
    menu_seek_from_x = cx;
    menu_seek_from_y = cy;
    menu_seek_posted = 1;
    post_mouse_move();
    return 0;
}

/* Press the live widget under a tap point (game coords), if any. Returns 1
 * if a widget was pressed. The widget rects are the game's own clickable
 * areas (igi_menu_widgets), so this is exact -- it needs no pixel-perfect
 * cursor and cannot land on the wrong item. The D-pad presses widgets
 * this way (the -7 command field); the tap does the same. (PR #6.)
 *
 * d591cf0e replaced this with a nearest-widget search inside a 64 game-px
 * margin, which activates the WRONG widget in dense screens (configuration
 * rows are closer than 64px apart) and injected arrow keys for wide rows.
 * Restored to exact containment: the tap must be inside the widget rect
 * (plus a small 8px margin for finger imprecision -- far too small to reach
 * a neighbouring row).
 *
 * PR #10 (Issue 5): a tap on a VALUE widget (ListBox/ToggleBox) sends an
 * arrow key instead of -7 -- a value widget changes value only on
 * LEFT/RIGHT arrow keys (proven by the D-pad path), never on -7. Tap in
 * the LEFT third of the rect (the `<` arrow zone) -> DIK_LEFT; tap in the
 * RIGHT third or the centre (the `>` arrow zone / the value itself) ->
 * DIK_RIGHT. One tap = one step. The key is held for 2 polls (released
 * in front_touch via arrow_key_held) so the game's once-per-frame input
 * poll sees it down. A plain button (MenuText) keeps -7
 * (igi_menu_activate_widget()). Dialog buttons (Sim/Nao, OK/Cancelar)
 * ignore -7 and only respond to a real mouse click -- if one does not
 * respond to -7, that is a separate open item (report the widget's class
 * from the "menu widget" log); do NOT invent a click mechanism. */
static int menu_tap_activate(int32_t gx, int32_t gy)
{
    const int32_t margin = 8;
    IgiMenuWidget v[64];
    int focus = -1;
    int n = igi_menu_widgets(v, 64, &focus);
    (void)focus;
    /* PR #11 (Issue 2): widen the tap targets of vertically-stacked plain
     * buttons (the pause menu rows) to the full game width. A MenuText's
     * runtime rect is its text width (~100 px), so a tap just off the text
     * misses even though the panel is wide -- and the script CANNOT widen
     * a MenuText (it has no geometry args; the game's MenuFrame layout
     * sizes it from the text), so the widening is done here, in the
     * hit-test, not in the patch. Only plain buttons (is_value == 0) in a
     * Y band shared with no other widget are widened: a value row's label
     * + ListBox/ToggleBox share a Y band, so their left/right tap zones
     * are preserved, and a value widget's own rect (with its arrow zones)
     * is never widened. A tap anywhere on a widened row's band activates
     * that row -- the standard full-width-row behaviour. */
    for (int i = 0; i < n; i++) {
        int32_t x0 = v[i].x, x1 = v[i].x + v[i].w;
        if (!v[i].is_value) {
            int shares_y = 0;
            for (int j = 0; j < n; j++) {
                if (j == i)
                    continue;
                if (v[j].y < v[i].y + v[i].h && v[i].y < v[j].y + v[j].h) {
                    shares_y = 1;
                    break;
                }
            }
            if (!shares_y) {
                x0 = 0;     /* full game width (menus are 640x480) */
                x1 = 640;
            }
        }
        if (gx >= x0 - margin && gx < x1 + margin &&
            gy >= v[i].y - margin && gy < v[i].y + v[i].h + margin) {
            if (v[i].is_value) {
                /* Value widget: arrow key by tap zone. Left third ->
                 * previous value; right third / centre -> next value
                 * (a ToggleBox flips on either arrow). Release any key
                 * still held from an earlier tap first, so no key sticks. */
                uint8_t dik = (gx < v[i].x + v[i].w / 3) ? DIK_LEFT : DIK_RIGHT;
                if (arrow_key_held) {
                    pad_key(arrow_key_held, 0);
                    arrow_key_held = 0;
                }
                pad_key(dik, 1);
                arrow_key_held = dik;
                arrow_key_frames = 2;
                return 1;
            }
            igi_menu_activate_widget(v[i].widget);
            return 1;
        }
    }
    return 0;
}

static void front_menu_touch(const TouchReport *t, int computer)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    int tap_move = (int)(TAP_MOVE_FRAC * dw);
    if (tap_move < 8)
        tap_move = 8;
    int down = 0;
    for (int i = 0; i < t->n; i++)
        down |= !t->r[i].released;
    if (!down) {
        if (menu_clicking)
            pad_mouse_button(0, 0);
        /* A tap (a short, still touch) clicks on release -- but only once
         * the cursor has actually arrived on the tapped point. If it is
         * still travelling (a quick tap), defer the click: keep steering
         * to the tap point and fire it when the cursor arrives (handled
         * in front_touch via menu_click_pending). No click while the
         * controls screen waits for a key -- it would bind the mouse
         * button, which the pad does not have in play. */
        if (!touch_skip_release_click && menu_active && !menu_clicking && !tap_click && menu_moved <= tap_move &&
            menu_frames <= TAP_FRAMES && (computer ? igi_computer_active() : !pad_capturing_key())) {
            int32_t gx, gy;
            to_game(menu_last_x, menu_last_y, &gx, &gy);
            /* Menus' small buttons (OK, Cancel, Resume, etc.) are more
             * reliable when activated by their live widget rectangle than by
             * a queued mouse-up at the last interpolated cursor position. */
            if (!computer && menu_tap_activate(gx, gy)) {
                menu_active = menu_clicking = 0;
                menu_click_pending = 0;
                menu_seek_posted = 0;
                return;
            }
            /* PR #10 (Issue 2): raw touches. A menu tap that hit no
             * widget does NOTHING -- no cursor steering, no deferred
             * click (the cursor is removed). The seek + deferred-click
             * below is the MAP COMPUTER's relative-motion path only
             * (computer == 1); the computer is untouched. */
            if (computer) {
                /* The computer uses a relative trackpad cursor, not the
                 * finger's absolute point. Converge the game cursor on
                 * the touch point and click only after the guest reports
                 * arrival. */
                if (menu_seek_step(gx, gy)) {
                    pad_mouse_button(0, 1);
                    tap_click = TAP_CLICK_HOLD;
                } else {
                    menu_click_pending = 1;
                    menu_click_x = gx;
                    menu_click_y = gy;
                    menu_click_wait = 0;
                }
            }
        }
        touch_skip_release_click = 0;
        menu_active = menu_clicking = 0;
        return;
    }
    int x = t->r[0].x, y = t->r[0].y;
    if (!menu_active) {
        menu_active = 1;
        menu_last_x = x;
        menu_last_y = y;
        menu_origin_x = x;
        menu_origin_y = y;
        menu_moved = menu_frames = 0;
        menu_acc_x = menu_acc_y = 0.0f;
        menu_click_pending = 0;   /* a new touch supersedes a deferred tap */
        menu_seek_posted = 0;     /* ... and any seek step still in flight */
    }
    if (!computer) {
        /* PR #10 (Issue 2): raw touches -- the finger no longer steers
         * the cursor (no menu_seek_step every poll). A tap is detected
         * here (short, still touch: menu_moved/menu_frames) and
         * activated directly on release via menu_tap_activate(); a drag
         * does nothing in a menu. The cursor POSITION is still tracked
         * by the game for hit-testing and the D-pad highlight, but
         * touch does not move it. */
        menu_frames++;
        int dpx = x - menu_origin_x, dpy = y - menu_origin_y;
        if (dpx < 0) dpx = -dpx;
        if (dpy < 0) dpy = -dpy;
        menu_moved = dpx + dpy;
        menu_last_x = x;
        menu_last_y = y;
        return;
    }
    /* Map computer: relative motion from the finger's drag (trackpad). */
    int dx = x - menu_last_x, dy = y - menu_last_y;
    menu_moved += (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
    menu_frames++;
    float scale = touch_look_scale();
    menu_acc_x += (float)dx * scale;
    menu_acc_y += (float)dy * scale;
    menu_last_x = x;
    menu_last_y = y;
    int32_t mx = (int32_t)menu_acc_x, my = (int32_t)menu_acc_y;
    menu_acc_x -= (float)mx;
    menu_acc_y -= (float)my;
    mouse_motion(mx, my);
}

/* Gameplay touch state. */
static int gp_aim_id = -1, gp_aim_active, gp_aim_x, gp_aim_y;
static int gp_stick_id = -1, gp_stick_ax, gp_stick_ay;
static float gp_acc_x, gp_acc_y;
/* OpenIGI 2-frame look smoothing: the previous frame's look delta, so the
 * applied delta is the average of this frame and the last (removes the
 * quantization jitter that made a drag stutter). Reset on re-anchor. */
static float gp_prev_dx, gp_prev_dy;
/* The virtual stick's desired per-direction state (up/down/left/right),
 * merged with the physical left stick in platform_pump. */
static uint8_t vstick_want[4];

static void front_gameplay_reset(void)
{
    gp_aim_id = -1;
    gp_aim_active = 0;
    gp_stick_id = -1;
    gp_acc_x = gp_acc_y = 0.0f;
    gp_prev_dx = gp_prev_dy = 0.0f;
    vstick_want[0] = vstick_want[1] = vstick_want[2] = vstick_want[3] = 0;
}

static void front_gameplay_touch(const TouchReport *t)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    float scale = touch_look_scale();
    int stick_radius = (int)(STICK_RADIUS_FRAC * dw);
    int stick_dead = (int)(STICK_DEADZONE_FRAC * dw);
    if (stick_radius < 40)
        stick_radius = 40;
    if (stick_dead < 10)
        stick_dead = 10;

    /* OpenIGI roles: a finger's role is decided ONCE, at finger-down, by
     * where it lands, and never changes while it is down. A Look finger
     * stays Look even if it drags over a button (so the drag neither
     * stutters nor presses the button it crosses -- a Look drag must
     * never fire); a Button finger stays Button; the stick / joystick
     * finger stays the stick. The current aim, stick and joystick
     * fingers are therefore recognised by id first and are NOT
     * re-hit-tested against the buttons each frame. Only a finger that
     * is none of those is hit-tested, to decide whether it is a Button
     * finger or a new aim / stick finger. */
    int joy_id = -1;
    float joy_x = 0.0f, joy_y = 0.0f;
    int new_aim_id = -1, new_aim_x = 0, new_aim_y = 0;
    int new_stick_id = -1, stick_x = 0, stick_y = 0;
    int have_stick = 0;
    if (onscreen_buttons_on)
        android_buttons_layout();
    uint8_t want[AB_COUNT] = { 0 };
    for (int i = 0; i < t->n; i++) {
        int px = t->r[i].x, py = t->r[i].y;
        SDL_FingerID id = t->r[i].id;
        if (gp_aim_active && id == (SDL_FingerID)gp_aim_id) {
            new_aim_id = (int)id;
            new_aim_x = px;
            new_aim_y = py;
            continue;
        }
        if (gp_stick_id >= 0 && id == (SDL_FingerID)gp_stick_id) {
            new_stick_id = (int)id;
            stick_x = px;
            stick_y = py;
            have_stick = 1;
            continue;
        }
        if (android_stick_finger >= 0 && id == (SDL_FingerID)android_stick_finger) {
            joy_id = (int)id;
            joy_x = (float)px;
            joy_y = (float)py;
            want[AB_STICK] = 1;   /* keep the stick showing pressed */
            continue;
        }
        /* A new finger: on a button (when on) it is a Button finger;
         * otherwise it is a candidate aim / stick finger. In SPLIT mode
         * the left half is the virtual stick, the right half aims; in
         * DRAG mode every finger aims. With the buttons on, the SPLIT
         * left-half stick is off (the joystick is the stick) and every
         * finger not on a button aims. */
        if (onscreen_buttons_on) {
            int hit = android_button_hit((float)px, (float)py);
            if (hit >= 0) {
                if (hit == AB_STICK) {
                    joy_id = (int)id;
                    joy_x = (float)px;
                    joy_y = (float)py;
                }
                want[hit] = 1;
                continue;
            }
        }
        int left = !onscreen_buttons_on && touch_mode == PAD_TOUCH_SPLIT && px < dw / 2;
        if (left) {
            if (new_stick_id < 0) {
                new_stick_id = (int)id;
                stick_x = px;
                stick_y = py;
                have_stick = 1;
            }
        } else {
            if (new_aim_id < 0) {
                new_aim_id = (int)id;
                new_aim_x = px;
                new_aim_y = py;
            }
        }
    }
    if (onscreen_buttons_on) {
        for (int i = 0; i < AB_COUNT; i++) {
            if (i == AB_SKIP)
                continue;   /* Skip never shows in gameplay */
            android_button_set(i, want[i]);
        }
    }

    /* Aim: relative motion of the aim finger, applied only when the SAME
     * finger drove the view last frame too; a finger newly promoted to aim
     * just re-anchors, so a recycled touch id can never make the view jump.
     * OpenIGI 2-frame smoothing: the applied delta is the average of this
     * frame's and the previous frame's delta, so the drag tracks the
     * finger 1:1 with no jump on finger-down and no stutter while dragging. */
    if (new_aim_id >= 0 && gp_aim_active && new_aim_id == gp_aim_id) {
        int dx = new_aim_x - gp_aim_x, dy = new_aim_y - gp_aim_y;
        float fdx = (float)dx * scale, fdy = (float)dy * scale;
        float sdx = (fdx + gp_prev_dx) * 0.5f, sdy = (fdy + gp_prev_dy) * 0.5f;
        gp_prev_dx = fdx;
        gp_prev_dy = fdy;
        gp_acc_x += sdx;
        gp_acc_y += sdy;
        int32_t mx = (int32_t)gp_acc_x, my = (int32_t)gp_acc_y;
        gp_acc_x -= (float)mx;
        gp_acc_y -= (float)my;
        mouse_motion(mx, my);
    } else {
        gp_acc_x = gp_acc_y = 0.0f;
        gp_prev_dx = gp_prev_dy = 0.0f;
    }
    gp_aim_active = new_aim_id >= 0;
    gp_aim_id = new_aim_id;
    gp_aim_x = new_aim_x;
    gp_aim_y = new_aim_y;

    /* Virtual movement stick (SPLIT left half): publish the wanted
     * directions; platform_pump merges them with the physical stick. */
    if (have_stick) {
        if (new_stick_id != gp_stick_id) {
            gp_stick_ax = stick_x;
            gp_stick_ay = stick_y;
        }
        gp_stick_id = new_stick_id;
        int ox = stick_x - gp_stick_ax, oy = stick_y - gp_stick_ay;
        int thr = (int)(stick_radius * 0.4f);
        if (thr < stick_dead)
            thr = stick_dead;
        vstick_want[0] = oy < -thr;
        vstick_want[1] = oy > thr;
        vstick_want[2] = ox < -thr;
        vstick_want[3] = ox > thr;
    } else {
        gp_stick_id = -1;
        vstick_want[0] = vstick_want[1] = vstick_want[2] = vstick_want[3] = 0;
    }

    /* On-screen joystick (when on): the finger on it anchors at the
     * joystick's centre and drives the movement stick by deflection,
     * replacing the SPLIT left-half stick above (which is off when the
     * buttons are on). The knob follows the finger, clamped inside the
     * ring; directions flip at ~40% deflection, as the pad's 40/128. */
    if (onscreen_buttons_on) {
        if (joy_id >= 0) {
            float cx = android_rects[AB_STICK].cx, cy = android_rects[AB_STICK].cy;
            float r = android_rects[AB_STICK].w * 0.5f;
            float dx = joy_x - cx, dy = joy_y - cy;
            float len = sqrtf(dx * dx + dy * dy);
            float cl = len > r * 0.70f ? r * 0.70f : len;   /* knob stays in the ring */
            if (len > 0.001f) {
                android_stick_kx = dx / len * cl;
                android_stick_ky = dy / len * cl;
            } else {
                android_stick_kx = android_stick_ky = 0.0f;
            }
            int thr = (int)(r * 0.4f);
            if (thr < stick_dead)
                thr = stick_dead;
            vstick_want[0] = dy < -thr;
            vstick_want[1] = dy > thr;
            vstick_want[2] = dx < -thr;
            vstick_want[3] = dx > thr;
            android_stick_finger = joy_id;
        } else {
            android_stick_finger = -1;
            android_stick_kx = android_stick_ky = 0.0f;
            vstick_want[0] = vstick_want[1] = vstick_want[2] = vstick_want[3] = 0;
        }
    }
}

/* Motion never creates a finger. In particular, ignore any late motion that
 * SDL delivers after UP so it cannot resurrect a released tap as a stuck
 * active finger. */
static void touch_finger_motion(SDL_FingerID id, float nx, float ny)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    for (int i = 0; i < MAX_FINGERS; i++) {
        if (fingers[i].active && !fingers[i].released && fingers[i].id == id) {
            fingers[i].x = nx * dw;
            fingers[i].y = ny * dh;
            return;
        }
    }
}

static void front_touch(void)
{
    /* Release a held tap click once the game has had polls to see it. */
    if (tap_click && --tap_click == 0)
        pad_mouse_button(0, 0);
    /* PR #10 (Issue 5): release an arrow key pressed by a tap on a value
     * widget (ListBox/ToggleBox) after 2 polls, so the game's
     * once-per-frame input poll sees it down for at least one frame. */
    if (arrow_key_held && --arrow_key_frames <= 0) {
        pad_key(arrow_key_held, 0);
        arrow_key_held = 0;
    }
    if (!front_touch_on)
        return;
    TouchReport t;
    touch_report_build(&t);
    /* Customise Controls mode (PR #9): the buttons are dragged/resized
     * here, never as game input. The game is in gameplay (the pause menu
     * was popped by the entry's Click), so no mode computation is needed;
     * every touch is swallowed by the customise branch. */
    if (g_customise_mode) {
        front_customise_touch(&t);
        return;
    }
    /* Mode: 0 = menus / map computer, 1 = gameplay, 2 = in-engine cutscene.
     * The cutscene shows only the Skip button (Escape); the computer shows
     * only Map (tap it to close the map); gameplay shows the full set. */
    int computer = igi_computer_active();
    int32_t menu_cursor_x = 0, menu_cursor_y = 0;
    int menu_open = !computer && igi_menu_cursor(&menu_cursor_x, &menu_cursor_y);
    int mode;
    if (onscreen_buttons_on && igi_ui_state() == AND_UI_CUTSCENE)
        mode = 2;
    /* Pausing does not change the guest's gameplay state. When a menu window
     * is open over gameplay (pause/options/mission dialogs), route touch to
     * its click path instead of treating it as camera aim. */
    else if (!computer && pad_in_gameplay() && !menu_open)
        mode = 1;
    else
        mode = 0;
    /* On a change of mode, let go of anything the old mode held and forget
     * its touch, so nothing sticks and the new mode starts fresh. */
    static int last_mode = -1;
    if (mode != last_mode) {
        if (last_mode == 1)
            front_gameplay_reset();
        else if (last_mode == 0)
            front_menu_reset();
        android_buttons_release_all();
        last_mode = mode;
    }
    if (mode == 2) {
        /* Cutscene: only Skip is live. A finger on it presses Escape (the
         * PC skip key); anything else is ignored while the cutscene plays. */
        android_buttons_layout();
        int on_skip = 0;
        for (int i = 0; i < t.n; i++) {
            if (android_button_hit((float)t.r[i].x, (float)t.r[i].y) == AB_SKIP) {
                on_skip = 1;
                break;
            }
        }
        android_button_set(AB_SKIP, on_skip);
        return;
    }
    if (mode == 1) {
        touch_menu_tap_pending = 0;
        front_gameplay_touch(&t);
        return;
    }
    /* Menus / map computer. While the computer is up, a finger on the Map
     * button closes the map (MapComputer) instead of working the trackpad;
     * the touch is swallowed while it is held. */
    if (onscreen_buttons_on && computer) {
        touch_menu_tap_pending = 0;
        android_buttons_layout();
        int on_map = 0;
        for (int i = 0; i < t.n; i++) {
            if (android_button_hit((float)t.r[i].x, (float)t.r[i].y) == AB_MAP) {
                on_map = 1;
                break;
            }
        }
        android_button_set(AB_MAP, on_map);
        if (on_map)
            return;
    }
    /* SDL may deliver a complete tap between two game polls. Capture the
     * release in the event handler and consume it here so widget activation
     * does not depend on the old finger being visible for an extra frame. */
    if (mode == 0 && !computer && touch_menu_tap_pending) {
        int32_t gx, gy;
        to_game(touch_menu_tap_x, touch_menu_tap_y, &gx, &gy);
        touch_menu_tap_pending = 0;
        menu_active = menu_clicking = 0;
        if (!pad_capturing_key() && menu_tap_activate(gx, gy)) {
            menu_click_pending = 0;
            menu_seek_posted = 0;
            /* The same finger-up remains in TouchReport for one poll. Do not
             * activate it again through front_menu_touch's release path. */
            touch_skip_release_click = 1;
        }
        /* PR #10 (Issue 2): raw touches -- if the tap hit no widget,
         * do NOTHING (no cursor steering, no deferred click). The
         * deferred-click machinery below is the map computer's only
         * (it sets menu_click_pending); a menu tap on empty space is
         * inert. */
    }
    /* A deferred tap click -- MAP COMPUTER ONLY (PR #10): the computer's
     * release path sets menu_click_pending when the cursor has not yet
     * arrived on the tapped point (relative motion). Keep steering to the
     * tap point and fire the click once the cursor is on it; give up after
     * a short wait so a stale tap never clicks later. Only while no finger
     * is down -- a new touch supersedes it (front_menu_touch clears it).
     * Menu taps never set this (raw touches: direct activation or
     * nothing). */
    if (menu_click_pending && t.n == 0 && !tap_click) {
        if (menu_seek_step(menu_click_x, menu_click_y)) {
            pad_mouse_button(0, 1);
            tap_click = TAP_CLICK_HOLD;
            menu_click_pending = 0;
        } else if (++menu_click_wait > 60) {
            menu_click_pending = 0;
        }
    }
    front_menu_touch(&t, computer);
}

/* ---- game controller ---------------------------------------------------- */
/* SDL_GameController (a Bluetooth / USB pad on Android). Buttons and sticks
 * drive the same pad controls the Vita uses (pad_input.h), so Options ->
 * Controls bindings apply unchanged. */

static SDL_GameController *controller;
static const struct {
    SDL_GameControllerButton button;
    PadControl control;
} controller_map[] = {
    { SDL_CONTROLLER_BUTTON_A, PAD_CROSS },
    { SDL_CONTROLLER_BUTTON_B, PAD_CIRCLE },
    { SDL_CONTROLLER_BUTTON_X, PAD_SQUARE },
    { SDL_CONTROLLER_BUTTON_Y, PAD_TRIANGLE },
    { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, PAD_L },
    { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PAD_R },
    { SDL_CONTROLLER_BUTTON_BACK, PAD_SELECT },
    { SDL_CONTROLLER_BUTTON_START, PAD_START },
    { SDL_CONTROLLER_BUTTON_DPAD_UP, PAD_DPAD_UP },
    { SDL_CONTROLLER_BUTTON_DPAD_DOWN, PAD_DPAD_DOWN },
    { SDL_CONTROLLER_BUTTON_DPAD_LEFT, PAD_DPAD_LEFT },
    { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, PAD_DPAD_RIGHT },
    { SDL_CONTROLLER_BUTTON_LEFTSTICK, PAD_L3 },
    { SDL_CONTROLLER_BUTTON_RIGHTSTICK, PAD_R3 },
};
#define N_CONTROLLER_BUTTONS (sizeof(controller_map) / sizeof(controller_map[0]))

/* Spare buttons, unbound by default (see igi_controls.h): the Vita's
 * L2/R2 map to the controller's triggers here. */
static const struct {
    SDL_GameControllerButton button;
    PadControl control;
} controller_ext_map[] = {
    { SDL_CONTROLLER_BUTTON_LEFTSTICK, PAD_L3 },
    { SDL_CONTROLLER_BUTTON_RIGHTSTICK, PAD_R3 },
};
#define N_CONTROLLER_EXT (sizeof(controller_ext_map) / sizeof(controller_ext_map[0]))

/* Left stick directions, and the right stick's last axes (read in
 * platform_pump, scaled by elapsed time like the Vita's right stick). */
static const PadControl stick_controls[4] = { PAD_LSTICK_UP, PAD_LSTICK_DOWN, PAD_LSTICK_LEFT, PAD_LSTICK_RIGHT };
static uint8_t cstick_held[4];
static int16_t ctrl_lx, ctrl_ly, ctrl_rx, ctrl_ry;
static uint64_t last_look;

#define CTRL_DEADZONE 8000   /* SDL axis range is -32768..32767 */
#define CTRL_STICK_THRESHOLD 13000
#define LOOK_PER_UNIT 9.0f   /* mouse counts per second per axis unit (Vita) */

static int ctrl_deadzone(int v)
{
    if (v > -CTRL_DEADZONE && v < CTRL_DEADZONE)
        return 0;
    return v;
}

/* Right stick deflection -> mouse counts per second (gameplay), or a fixed
 * slow menu cursor (menus), like the Vita's look_speed. */
static float ctrl_look_speed(int v)
{
    if (!v)
        return 0.0f;
    if (pad_in_gameplay())
        return (float)v / 32768.0f * 900.0f * stick_sensitivity;
    float n = (float)((v < 0 ? -v : v) - CTRL_DEADZONE) / (float)(32767 - CTRL_DEADZONE);
    if (n > 1.0f)
        n = 1.0f;
    float s = 650.0f * (0.25f * n + 0.75f * n * n);
    return v < 0 ? -s : s;
}

static void controller_open(int device_index)
{
    if (controller)
        return;
    if (!SDL_IsGameController(device_index))
        return;
    controller = SDL_GameControllerOpen(device_index);
    if (controller)
        rt_log("android: controller opened: %s", SDL_GameControllerName(controller));
}

static void controller_close(void)
{
    if (!controller)
        return;
    SDL_GameControllerClose(controller);
    controller = NULL;
    ctrl_lx = ctrl_ly = ctrl_rx = ctrl_ry = 0;
    for (int i = 0; i < 4; i++)
        if (cstick_held[i]) {
            cstick_held[i] = 0;
            pad_control(stick_controls[i], 0);
        }
}

/* ---- events ------------------------------------------------------------- */

static void handle_key_event(const SDL_Event *e)
{
    int down = e->type == SDL_KEYDOWN;
    /* Customise Controls mode (PR #9): Escape (hardware keyboard) or the
     * Android Back button exits customise mode (saving the layout) and the
     * key is swallowed -- it must not also pause/unpause the game. The Back
     * button has no DIK mapping (platform_sdl_to_dik returns 0 for it), so
     * it is recognised by scancode here. */
    if (g_customise_mode && down && !e->key.repeat &&
        (e->key.keysym.scancode == SDL_SCANCODE_ESCAPE ||
         e->key.keysym.scancode == SDL_SCANCODE_AC_BACK)) {
        android_customise_exit();
        return;
    }
    uint8_t dik = platform_sdl_to_dik(e->key.keysym.scancode);
    if (dik && !e->key.repeat) {
        g_key_state[dik] = down ? 0x80 : 0;
        platform_push_key(dik, down);
    }
    uint32_t vk = platform_sdl_to_vk(e->key.keysym.scancode);
    if (vk) {
        uint32_t lparam = 1u | ((uint32_t)(dik & 0x7F) << 16) | (dik & 0x80 ? 1u << 24 : 0u);
        if (!down)
            lparam |= 0xC0000000u;
        else if (e->key.repeat)
            lparam |= 0x40000000u;
        int sys = (e->key.keysym.mod & KMOD_ALT) != 0;
        user32_post_message(down ? (sys ? 0x0104u : 0x0100u) : (sys ? 0x0105u : 0x0101u), vk, lparam);
        if (down && (vk == 0x08 || vk == 0x0D || vk == 0x1B || vk == 0x09))
            user32_post_message(0x0102, vk, lparam);
    }
}

static void handle_event(const SDL_Event *e)
{
    static int no_host_input = -1;
    if (no_host_input < 0)
        no_host_input = bench_enabled();
    if (no_host_input && e->type != SDL_QUIT && e->type != SDL_APP_TERMINATING &&
        e->type != SDL_APP_WILLENTERBACKGROUND && e->type != SDL_APP_DIDENTERFOREGROUND)
        return;
    switch (e->type) {
    case SDL_QUIT:
        user32_post_message(0x0010, 0, 0);   /* WM_CLOSE */
        break;
    case SDL_APP_TERMINATING:
        rt_log("android: terminating");
        platform_shutdown();
        exit(0);
        break;
    case SDL_APP_WILLENTERBACKGROUND:
        if (!atomic_exchange(&g_suspended, 1)) {
            rt_log("android: backgrounded -- pausing");
            dsound_audio_pause(1);
        }
        break;
    case SDL_APP_DIDENTERFOREGROUND:
        if (atomic_exchange(&g_suspended, 0)) {
            rt_log("android: foregrounded -- continuing");
            dsound_audio_pause(0);
        }
        break;
    case SDL_APP_LOWMEMORY:
        rt_log("android: low memory warning");
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP:
        handle_key_event(e);
        break;
    case SDL_TEXTINPUT:
        for (const unsigned char *p = (const unsigned char *)e->text.text; *p; p++)
            if (*p >= 0x20 && *p < 0x80)
                user32_post_message(0x0102, *p, 1);
        break;
    case SDL_MOUSEMOTION:
        {
            int dx, dy, dw, dh, ww, wh;
            mouse_to_drawable(e->motion.x, e->motion.y, &dx, &dy);
            g_mouse.dx += e->motion.xrel;
            g_mouse.dy += e->motion.yrel;
            if (window) {
                SDL_GetWindowSize(window, &ww, &wh);
                platform_get_drawable_size(&dw, &dh);
                if (ww > 0 && wh > 0) {
                    g_mouse.dx += (int)((int64_t)e->motion.xrel * dw / ww) - e->motion.xrel;
                    g_mouse.dy += (int)((int64_t)e->motion.yrel * dh / wh) - e->motion.yrel;
                }
            }
            to_game(dx, dy, &g_mouse.x, &g_mouse.y);
        }
        user32_post_message(0x0200, 0, ((uint32_t)g_mouse.y << 16) | ((uint32_t)g_mouse.x & 0xFFFFu));
        break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        int down = e->type == SDL_MOUSEBUTTONDOWN;
        int b = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 :
                e->button.button == SDL_BUTTON_MIDDLE ? 2 : 3;
        g_mouse.buttons[b] = down ? 0x80 : 0;
        int dx, dy;
        mouse_to_drawable(e->button.x, e->button.y, &dx, &dy);
        to_game(dx, dy, &g_mouse.x, &g_mouse.y);
        static const uint32_t msgs[3][2] = { { 0x0202, 0x0201 }, { 0x0205, 0x0204 }, { 0x0208, 0x0207 } };
        if (b < 3)
            user32_post_message(msgs[b][down], 0, ((uint32_t)g_mouse.y << 16) | ((uint32_t)g_mouse.x & 0xFFFFu));
        break;
    }
    case SDL_MOUSEWHEEL:
        g_mouse.dz += e->wheel.y * 120;
        break;
    case SDL_FINGERDOWN:
        touch_finger_down(e->tfinger.fingerId, e->tfinger.x, e->tfinger.y);
        break;
    case SDL_FINGERMOTION:
        touch_finger_motion(e->tfinger.fingerId, e->tfinger.x, e->tfinger.y);
        break;
    case SDL_FINGERUP:
        touch_finger_up(e->tfinger.fingerId);
        break;
    case SDL_CONTROLLERDEVICEADDED:
        controller_open(e->cdevice.which);
        break;
    case SDL_CONTROLLERDEVICEREMOVED:
        controller_close();
        break;
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP: {
        int down = e->type == SDL_CONTROLLERBUTTONDOWN;
        for (unsigned i = 0; i < N_CONTROLLER_BUTTONS; i++)
            if (controller_map[i].button == e->cbutton.button)
                pad_control(controller_map[i].control, down);
        break;
    }
    case SDL_CONTROLLERAXISMOTION:
        switch (e->caxis.axis) {
        case SDL_CONTROLLER_AXIS_LEFTX: ctrl_lx = e->caxis.value; break;
        case SDL_CONTROLLER_AXIS_LEFTY: ctrl_ly = e->caxis.value; break;
        case SDL_CONTROLLER_AXIS_RIGHTX: ctrl_rx = e->caxis.value; break;
        case SDL_CONTROLLER_AXIS_RIGHTY: ctrl_ry = e->caxis.value; break;
        default: break;
        }
        break;
    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
            user32_post_message(0x001C, 1, 0);   /* WM_ACTIVATEAPP */
            user32_post_message(0x0006, 1, 0);   /* WM_ACTIVATE */
        } else if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            memset(g_key_state, 0, sizeof(g_key_state));
        }
        break;
    default:
        break;
    }
}

void platform_pump(void)
{
    android_power_checkpoint();   /* park the loop while suspended */
    platform_scripted_input();
    if (bench_enabled())
        return;   /* the benchmark drives the game; real input would disturb it */
    SDL_Event e;
    while (SDL_PollEvent(&e))
        handle_event(&e);

    /* Touch (front panel): menu tap-to-click, gameplay drag-to-look, SPLIT
     * virtual stick. Runs every pump from the finger table, like the Vita. */
    front_touch();
    /* Retire lifted fingers only after front_touch has consumed this frame's
     * report. The next poll then runs the normal release/tap path. */
    for (int i = 0; i < MAX_FINGERS; i++)
        if (fingers[i].active && fingers[i].released)
            fingers[i].active = 0;

    /* Controller sticks: left stick = four movement controls (OR'd with the
     * touch virtual stick -- pad_control is not reference counted, so the
     * two sources share one press per direction, like the Vita); right
     * stick = relative mouse look, scaled by elapsed time.
     * PR #8: the virtual-stick merge MUST run on a touch-only phone
     * (controller == NULL). It used to live inside `if (controller)`, so
     * vstick_want was never published and the joystick could never move
     * the player -- the Vita merges it unconditionally every pump. Only
     * the physical right-stick look stays controller-gated. */
    {
        int lx = 0, ly = 0;
        if (controller) {
            lx = ctrl_deadzone(ctrl_lx);
            ly = ctrl_deadzone(ctrl_ly);
        }
        uint8_t want[4] = { ly < -CTRL_STICK_THRESHOLD, ly > CTRL_STICK_THRESHOLD,
                            lx < -CTRL_STICK_THRESHOLD, lx > CTRL_STICK_THRESHOLD };
        for (int i = 0; i < 4; i++) {
            uint8_t w = want[i] || vstick_want[i];
            if (w != cstick_held[i]) {
                cstick_held[i] = w;
                pad_control(stick_controls[i], w);
            }
        }
    }
    if (controller) {
        uint64_t now = SDL_GetPerformanceCounter();
        if (last_look) {
            float dt = (float)(now - last_look) / (float)SDL_GetPerformanceFrequency();
            if (dt > 0.1f)
                dt = 0.1f;
            if (dt > 0.0f) {
                int rx = ctrl_deadzone(ctrl_rx), ry = ctrl_deadzone(ctrl_ry);
                static float acc_x, acc_y;
                acc_x += ctrl_look_speed(rx) * dt;
                acc_y += ctrl_look_speed(ry) * dt;
                int32_t mx = (int32_t)acc_x, my = (int32_t)acc_y;
                acc_x -= (float)mx;
                acc_y -= (float)my;
                mouse_motion(mx, my);
            }
        }
        last_look = now;
    }
}

void platform_wait(void)
{
    SDL_Event e;
    if (SDL_WaitEventTimeout(&e, 10))
        handle_event(&e);
    platform_pump();
}

#endif
