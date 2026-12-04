/* SDL2 implementation of the platform layer (desktop). */
#if !defined(__vita__) && !defined(__ANDROID__)
#include "platform.h"
#include "bench.h"
#include "runtime.h"

#include <SDL.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#endif


static SDL_Window *window;
static SDL_GLContext gl;
static int mode_w = 640, mode_h = 480;
static int window_shown;


/* ---- window ------------------------------------------------------------- */

void platform_init(void)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0)
        rt_fatal(NULL, "SDL_Init: %s", SDL_GetError());
}

void platform_create_window(int w, int h, const char *title)
{
    if (window)
        return;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    mode_w = w;
    mode_h = h;
    window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w * 2, h * 2,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE);
    if (!window)
        rt_fatal(NULL, "SDL_CreateWindow: %s", SDL_GetError());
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
        SDL_SetWindowSize(window, w * 2, h * 2);
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    if (!gl) {
        gl = SDL_GL_CreateContext(window);
        if (!gl)
            rt_fatal(NULL, "SDL_GL_CreateContext: %s", SDL_GetError());
        const char *vs = getenv("IGI_VSYNC");
        SDL_GL_SetSwapInterval(vs && vs[0] == '0' ? 0 : 1);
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
    SDL_GL_GetDrawableSize(window, w, h);
}

/* Window title with the frame rate, made on the GL thread at the swap and set on
 * the main thread (window calls belong there) by platform_pump. */
static char pending_title[96];
static atomic_int title_pending;

void platform_swap(void)
{
    /* Frame rate and average frame time in the title, refreshed once a second. */
    static Uint64 last, freq;
    static unsigned frames;
    if (!freq) {
        freq = SDL_GetPerformanceFrequency();
        last = SDL_GetPerformanceCounter();
    }
    frames++;
    Uint64 now = SDL_GetPerformanceCounter();
    if (now - last >= freq && !atomic_load(&title_pending)) {
        double secs = (double)(now - last) / (double)freq;
        snprintf(pending_title, sizeof(pending_title), "Project IGI - %.1f fps (%.1f ms)", frames / secs,
                 secs * 1000.0 / frames);
        atomic_store(&title_pending, 1);
        frames = 0;
        last = now;
    }
    SDL_GL_SwapWindow(window);
}

void platform_gl_init(void)
{
    if (SDL_GL_MakeCurrent(window, gl) != 0)
        rt_fatal(NULL, "SDL_GL_MakeCurrent: %s", SDL_GetError());
}

void platform_gl_release(void)
{
    SDL_GL_MakeCurrent(window, NULL);
}

void platform_service_main(void)
{
#if defined(__APPLE__)
    /* Runs blocks the GL thread queued on the main queue (context updates in the swap). */
    if (pthread_main_np())
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
#endif
}

/* Mouse capture requested by DirectInput; re-applied whenever the window gets focus,
 * because macOS ignores relative mode for an unfocused window. */
static int mouse_capture_wanted;

static void apply_mouse_capture(void)
{
    if (!window)
        return;
    int on = mouse_capture_wanted && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
    SDL_SetWindowGrab(window, on ? SDL_TRUE : SDL_FALSE);
    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
}

void platform_capture_mouse(int on)
{
    mouse_capture_wanted = on;
    apply_mouse_capture();
}

/* Stop the audio thread (it reads guest memory) before the process goes away. */
void platform_shutdown(void)
{
    render_shutdown();
    SDL_Quit();
}

void platform_show_cursor(int show)
{
    SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE);
}

/* ---- events ------------------------------------------------------------- */

/* Window coordinates -> game resolution. */
static void to_game(int wx, int wy, int32_t *gx, int32_t *gy)
{
    int ww, wh;
    SDL_GetWindowSize(window, &ww, &wh);
    *gx = ww ? (int32_t)((int64_t)wx * mode_w / ww) : wx;
    *gy = wh ? (int32_t)((int64_t)wy * mode_h / wh) : wy;
}

static void handle_event(const SDL_Event *e)
{
    /* IGI_NO_HOST_INPUT=1 and benchmarks: automated runs ignore the real keyboard and mouse. */
    static int no_host_input = -1;
    if (no_host_input < 0)
        no_host_input = getenv("IGI_NO_HOST_INPUT") != NULL || bench_enabled();
    if (no_host_input && e->type != SDL_QUIT && e->type != SDL_WINDOWEVENT)
        return;
    switch (e->type) {
    case SDL_QUIT:
        user32_post_message(0x0010, 0, 0);   /* WM_CLOSE */
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        if (e->type == SDL_KEYDOWN && e->key.keysym.sym == SDLK_p && (e->key.keysym.mod & KMOD_GUI)) {
            g_trace_next_frame = 1;    /* Cmd+P: dump the next frame's draws */
            break;
        }
        int down = e->type == SDL_KEYDOWN;
        uint8_t dik = platform_sdl_to_dik(e->key.keysym.scancode);
        if (dik) {
            if (!e->key.repeat) {
                g_key_state[dik] = down ? 0x80 : 0;
                platform_push_key(dik, down);
            }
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
            /* Control characters that SDL does not deliver as text input. */
            if (down && (vk == 0x08 || vk == 0x0D || vk == 0x1B || vk == 0x09))
                user32_post_message(0x0102, vk, lparam);
        }
        break;
    }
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
    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
            apply_mouse_capture();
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
    /* Pumping Cocoa events is expensive; the game asks many times per frame. */
    static Uint64 last_pump;
    Uint64 now = SDL_GetPerformanceCounter();
    if (last_pump && now - last_pump < SDL_GetPerformanceFrequency() / 1000u)
        return;
    last_pump = now;
    if (atomic_load(&title_pending)) {
        SDL_SetWindowTitle(window, pending_title);
        atomic_store(&title_pending, 0);
    }
    platform_scripted_input();
    SDL_Event e;
    while (SDL_PollEvent(&e))
        handle_event(&e);
}

void platform_wait(void)
{
    SDL_Event e;
    if (SDL_WaitEventTimeout(&e, 10))
        handle_event(&e);
    platform_pump();
}

#endif
