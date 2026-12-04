/* Host platform layer (SDL2): window, GL context, input state, audio device. */
#ifndef IGI_PLATFORM_H
#define IGI_PLATFORM_H

#include <SDL.h>
#include <stdint.h>

void platform_init(void);
void platform_create_window(int w, int h, const char *title);
void platform_show_window(int show);
void platform_set_title(const char *title);
/* Stop audio before exiting; on the Vita this also ends the process. */
void platform_shutdown(void);
/* Pause (1) or resume (0) the audio device (dsound.c). Used by the Vita suspend
 * handler to stop feeding the audio hardware while the system is asleep. */
void dsound_audio_pause(int pause);
/* The SDL audio device the game already opened (0 if none), and its obtained
 * spec in *spec (when non-NULL). The startup intro video shares this device:
 * SDL allows only one open device on Android, and this one has a callback,
 * so SDL_QueueAudio on it would fail; the intro feeds dsound_intro_feed
 * instead and the mixer adds it to the stream. */
SDL_AudioDeviceID dsound_audio_device(SDL_AudioSpec *spec);
/* Hand decoded intro-video PCM (float, stereo, 44100 Hz) to the game's
 * mixer; it is added to the audio stream. Drops frames when the feed
 * runs ahead of the mixer. Thread-safe (single producer / consumer). */
void dsound_intro_feed(const float *pcm, int frames);
/* Drop any buffered intro audio (video skipped or ended). */
void dsound_intro_flush(void);

/* Switch the game's back-buffer resolution; creates the GL context on first use. */
void platform_set_video_mode(int w, int h);
void platform_get_video_mode(int *w, int *h);
/* Drawable size in pixels (may differ from the game resolution). */
void platform_get_drawable_size(int *w, int *h);
void platform_swap(void);
/* GL context ownership: platform_gl_init runs on the thread that makes every GL
 * call (initializes the context or makes it current there); platform_gl_release
 * gives up the calling thread's claim before another thread takes it. */
void platform_gl_init(void);
void platform_gl_release(void);
/* Called by the game thread while it waits for the GL thread (macOS: runs work
 * the GL thread queued on the main thread). */
void platform_service_main(void);
/* Stops the render thread (drains its queue); safe to call when it is not running. */
void render_shutdown(void);

/* Pump host events: posts Win32 messages and updates the input state below. */
void platform_pump(void);
/* Renderer: step to the next live diagnostic mode. */
void render_diag_cycle(void);
int render_overlay_enabled(void);
/* Draw the on-screen touch buttons (Vita onscreen_buttons=1); see render_backend.h. */
struct ButtonsCmd;
void render_onscreen_buttons(const struct ButtonsCmd *buttons);
#if defined(__vita__)
/* Draws the Vita on-screen touch buttons for this frame (no-op unless enabled). */
void platform_vita_draw_overlays(void);
#endif
#if defined(__ANDROID__)
/* Draws the Android on-screen touch buttons + the Skip button for this frame
 * (no-op unless enabled). Called once per presented frame, like the Vita's. */
void platform_android_draw_overlays(void);
/* The Skip button's rect (drawable pixels), for the startup sequence, which
 * hit-tests the same button before the game loop runs. */
void android_skip_button_rect(float *x, float *y, float *w, float *h);
/* A ButtonsCmd holding just the Skip button (pressed = held), for the startup
 * sequence's own drawing. The in-game cutscene Skip uses the same button
 * through platform_android_draw_overlays. */
void android_skip_buttons_cmd(struct ButtonsCmd *c, int pressed);
#endif
/* Block until at least one event is available, then pump. */
void platform_wait(void);
void platform_show_cursor(int show);
/* Keep the host cursor inside the window and report relative motion. */
void platform_capture_mouse(int on);

/* Keyboard state indexed by DirectInput DIK_* code. */
extern uint8_t g_key_state[256];
/* Set by the Cmd+P hotkey: log every draw of the next frame (1 = armed, 2 = tracing). */
extern int g_trace_next_frame;

/* Buffered keyboard events for DirectInput (DIK code, pressed). */
typedef struct KeyEvent {
    uint8_t dik;
    uint8_t down;
    uint32_t time;
} KeyEvent;
int platform_pop_key_event(KeyEvent *out);
void platform_push_key(uint8_t dik, int down);
/* Key press/release as from a keyboard: DirectInput state + buffer and, for the
 * menu keys (Esc, Enter, arrows), the matching Win32 key messages. */
void platform_key(uint8_t dik, int down);
/* SDL scancode -> DirectInput DIK code / Win32 virtual key. Shared by the
 * desktop and Android SDL backends (platform_sdl.c, platform_android.c); the
 * tables live in platform_common.c. The argument is an SDL_Scancode. */
uint8_t platform_sdl_to_dik(int scancode);
uint32_t platform_sdl_to_vk(int scancode);
/* Feed IGI_INPUT scripted events (testing aid); called from platform_pump. */
void platform_scripted_input(void);

/* Mouse: accumulated relative motion since the last read, absolute position, buttons. */
typedef struct MouseState {
    int32_t dx, dy, dz;
    int32_t x, y;
    uint8_t buttons[4];
} MouseState;
extern MouseState g_mouse;

/* Called by the platform for every translated window message. */
void user32_post_message(uint32_t msg, uint32_t wparam, uint32_t lparam);

#endif
