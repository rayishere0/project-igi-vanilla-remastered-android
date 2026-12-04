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
 * Suspend / resume mirrors the Vita: on SDL_APP_WILLENTERBACKGROUND the
 * audio is paused and the game loop parks at the input checkpoint (no new
 * GPU work while backgrounded); on SDL_APP_DIDENTERFOREGROUND it resumes
 * where it was. */
#if defined(__ANDROID__)
#include "platform.h"
#include "android_settings.h"
#include "bench.h"
#include "igi_fixes.h"
#include "pad_input.h"
#include <GL/gl.h>
#include "render_backend.h"
#include "runtime.h"

#include <SDL.h>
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
 * Off in Phase 1; the renderer already has the bk_buttons path for them.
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
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER |
                 SDL_INIT_GAMECONTROLLER) != 0)
        rt_fatal(NULL, "SDL_Init: %s", SDL_GetError());
    platform_android_apply_settings();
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
    /* Fullscreen at the display's native size; the game image is letterboxed
     * into it by the renderer (FrameParams vp_*), so the window never has to
     * match the game's back-buffer resolution. */
    SDL_DisplayMode dm;
    if (SDL_GetCurrentDisplayMode(0, &dm) != 0) {
        dm.w = w;
        dm.h = h;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    window = SDL_CreateWindow("Project IGI", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, dm.w, dm.h,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window)
        rt_fatal(NULL, "SDL_CreateWindow: %s", SDL_GetError());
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
    SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE);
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

/* Drawable (screen) pixels -> game resolution, through the game image's
 * place in the drawable (the renderer's viewport; full screen when the
 * first frame has not been presented yet). */
static void to_game(int dx, int dy, int32_t *gx, int32_t *gy)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    int vx = 0, vy = 0, vw = dw, vh = dh;
    render_backend_viewport(&vx, &vy, &vw, &vh);
    if (vw <= 0 || vh <= 0) {
        vw = dw;
        vh = dh;
        vx = vy = 0;
    }
    int x = (int)((int64_t)(dx - vx) * mode_w / vw);
    int y = (int)((int64_t)(dy - vy) * mode_h / vh);
    *gx = x < 0 ? 0 : x >= mode_w ? mode_w - 1 : x;
    *gy = y < 0 ? 0 : y >= mode_h ? mode_h - 1 : y;
}

static void post_mouse_move(void)
{
    user32_post_message(0x0200, 0, ((uint32_t)g_mouse.y << 16) | ((uint32_t)g_mouse.x & 0xFFFFu));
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
#define TAP_MOVE_FRAC 0.0125f    /* a touch moving less than this is a tap */
#define TAP_FRAMES 20            /* ... and lasting at most this many polls */
#define TAP_CLICK_HOLD 4         /* input polls a tap click is held down */
#define STICK_RADIUS_FRAC 0.094f /* drawable width for full stick deflection */
#define STICK_DEADZONE_FRAC 0.038f

typedef struct AndroidFinger {
    SDL_FingerID id;
    float x, y;      /* drawable pixels */
    int active;
} AndroidFinger;

#define MAX_FINGERS 8
static AndroidFinger fingers[MAX_FINGERS];

typedef struct TouchReport {
    int n;
    struct {
        SDL_FingerID id;
        int x, y;    /* drawable pixels */
    } r[MAX_FINGERS];
} TouchReport;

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
            return;
        }
    }
    for (int i = 0; i < MAX_FINGERS; i++) {
        if (!fingers[i].active) {
            fingers[i].active = 1;
            fingers[i].id = id;
            fingers[i].x = nx * dw;
            fingers[i].y = ny * dh;
            return;
        }
    }
}

static void touch_finger_up(SDL_FingerID id)
{
    for (int i = 0; i < MAX_FINGERS; i++)
        if (fingers[i].active && fingers[i].id == id)
            fingers[i].active = 0;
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
static int menu_active, menu_clicking, menu_last_x, menu_last_y, menu_moved, menu_frames;
static int menu_snapped;
static float menu_acc_x, menu_acc_y;

static void front_menu_reset(void)
{
    if (menu_clicking)
        pad_mouse_button(0, 0);
    menu_active = menu_clicking = menu_moved = menu_frames = menu_snapped = 0;
    menu_acc_x = menu_acc_y = 0.0f;
}

static void front_menu_touch(const TouchReport *t, int computer)
{
    int dw, dh;
    platform_get_drawable_size(&dw, &dh);
    int tap_move = (int)(TAP_MOVE_FRAC * dw);
    if (tap_move < 8)
        tap_move = 8;
    int down = t->n > 0;
    if (!down) {
        if (menu_clicking)
            pad_mouse_button(0, 0);
        /* A tap (a short, still touch) clicks on release: the cursor is
         * already resting on the item, so the click lands there. No click
         * while the controls screen waits for a key -- it would bind the
         * mouse button, which the pad does not have in play. */
        if (menu_active && !menu_clicking && !tap_click && menu_moved <= tap_move &&
            menu_frames <= TAP_FRAMES && (computer ? igi_computer_active() : !pad_capturing_key())) {
            pad_mouse_button(0, 1);
            tap_click = TAP_CLICK_HOLD;
        }
        menu_active = menu_clicking = menu_snapped = 0;
        return;
    }
    int x = t->r[0].x, y = t->r[0].y;
    if (!menu_active) {
        menu_active = 1;
        menu_last_x = x;
        menu_last_y = y;
        menu_moved = menu_frames = 0;
        menu_acc_x = menu_acc_y = 0.0f;
        menu_snapped = 0;
    }
    if (!computer) {
        /* Menus keep their own cursor and move it only by relative
         * DirectInput mouse motion (see runtime/src/igi_fixes.c
         * igi_menu_cursor). Snap to the touched point ONCE, on the
         * touch-down frame, then follow real movement only; re-chasing the
         * point every frame oscillates, because the game consumes the
         * posted motion a poll or two later. */
        menu_frames++;
        int dpx = x - menu_last_x, dpy = y - menu_last_y;
        menu_moved += (dpx < 0 ? -dpx : dpx) + (dpy < 0 ? -dpy : dpy);
        if (!menu_snapped || menu_moved > tap_move) {
            int32_t gx, gy, cx, cy;
            to_game(x, y, &gx, &gy);
            if (!igi_menu_cursor(&cx, &cy)) {
                cx = g_mouse.x;
                cy = g_mouse.y;
            }
            cx += g_mouse.dx;   /* motion posted but not yet read by the game */
            cy += g_mouse.dy;
            if (gx != cx || gy != cy) {
                g_mouse.dx += gx - cx;
                g_mouse.dy += gy - cy;
                g_mouse.x = gx;
                g_mouse.y = gy;
                post_mouse_move();
            }
            menu_snapped = 1;
            if (menu_moved > tap_move) {
                menu_last_x = x;
                menu_last_y = y;
                menu_moved = 0;
            }
        }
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
/* The virtual stick's desired per-direction state (up/down/left/right),
 * merged with the physical left stick in platform_pump. */
static uint8_t vstick_want[4];

static void front_gameplay_reset(void)
{
    gp_aim_id = -1;
    gp_aim_active = 0;
    gp_stick_id = -1;
    gp_acc_x = gp_acc_y = 0.0f;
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

    /* Find this frame's aim finger (prefer the previous one) and stick
     * finger. In SPLIT mode the left half is the virtual stick, the right
     * half aims; in DRAG mode every finger aims. */
    int new_aim_id = -1, new_aim_x = 0, new_aim_y = 0;
    int new_stick_id = -1, stick_x = 0, stick_y = 0;
    int have_stick = 0;
    for (int i = 0; i < t->n; i++) {
        int px = t->r[i].x, py = t->r[i].y;
        SDL_FingerID id = t->r[i].id;
        int left = touch_mode == PAD_TOUCH_SPLIT && px < dw / 2;
        if (left) {
            if (new_stick_id < 0 || id == (SDL_FingerID)gp_stick_id) {
                new_stick_id = (int)id;
                stick_x = px;
                stick_y = py;
                have_stick = 1;
            }
        } else {
            if (id == (SDL_FingerID)gp_aim_id) {
                new_aim_id = (int)id;
                new_aim_x = px;
                new_aim_y = py;
            } else if (new_aim_id < 0) {
                new_aim_id = (int)id;
                new_aim_x = px;
                new_aim_y = py;
            }
        }
    }

    /* Aim: relative motion of the aim finger, applied only when the SAME
     * finger drove the view last frame too; a finger newly promoted to aim
     * just re-anchors, so a recycled touch id can never make the view jump. */
    if (new_aim_id >= 0 && gp_aim_active && new_aim_id == gp_aim_id) {
        int dx = new_aim_x - gp_aim_x, dy = new_aim_y - gp_aim_y;
        gp_acc_x += (float)dx * scale;
        gp_acc_y += (float)dy * scale;
        int32_t mx = (int32_t)gp_acc_x, my = (int32_t)gp_acc_y;
        gp_acc_x -= (float)mx;
        gp_acc_y -= (float)my;
        mouse_motion(mx, my);
    } else {
        gp_acc_x = gp_acc_y = 0.0f;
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
}

static void front_touch(void)
{
    /* Release a held tap click once the game has had polls to see it. */
    if (tap_click && --tap_click == 0)
        pad_mouse_button(0, 0);
    if (!front_touch_on)
        return;
    TouchReport t;
    touch_report_build(&t);
    int computer = igi_computer_active();
    int gameplay = !computer && pad_in_gameplay();
    /* On a change of mode, let go of anything the old mode held and forget
     * its touch, so nothing sticks and the new mode starts fresh. */
    static int was_gameplay = -1;
    if (gameplay != was_gameplay) {
        if (was_gameplay == 1)
            front_gameplay_reset();
        else if (was_gameplay == 0)
            front_menu_reset();
        was_gameplay = gameplay;
    }
    if (gameplay)
        front_gameplay_touch(&t);
    else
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
        g_mouse.dx += e->motion.xrel;
        g_mouse.dy += e->motion.yrel;
        to_game(e->motion.x, e->motion.y, &g_mouse.x, &g_mouse.y);
        user32_post_message(0x0200, 0, ((uint32_t)g_mouse.y << 16) | ((uint32_t)g_mouse.x & 0xFFFFu));
        break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        int down = e->type == SDL_MOUSEBUTTONDOWN;
        int b = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 :
                e->button.button == SDL_BUTTON_MIDDLE ? 2 : 3;
        g_mouse.buttons[b] = down ? 0x80 : 0;
        to_game(e->button.x, e->button.y, &g_mouse.x, &g_mouse.y);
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
        touch_finger_down(e->tfinger.fingerId, e->tfinger.x, e->tfinger.y);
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

    /* Controller sticks: left stick = four movement controls (OR'd with the
     * touch virtual stick -- pad_control is not reference counted, so the
     * two sources share one press per direction, like the Vita); right
     * stick = relative mouse look, scaled by elapsed time. */
    if (controller) {
        int lx = ctrl_deadzone(ctrl_lx), ly = ctrl_deadzone(ctrl_ly);
        uint8_t want[4] = { ly < -CTRL_STICK_THRESHOLD, ly > CTRL_STICK_THRESHOLD,
                            lx < -CTRL_STICK_THRESHOLD, lx > CTRL_STICK_THRESHOLD };
        for (int i = 0; i < 4; i++) {
            uint8_t w = want[i] || vstick_want[i];
            if (w != cstick_held[i]) {
                cstick_held[i] = w;
                pad_control(stick_controls[i], w);
            }
        }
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
