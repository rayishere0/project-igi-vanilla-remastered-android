/* GL backend of the renderer: sets GL state through caches and draws, from the
 * commands render_gl.c sends (render_backend.h). It runs on the render thread
 * (or inline without it) and only ever uses its own copies of the front end's
 * state, so it never reads g_rs. */
#include "platform.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>   /* sinf/cosf for the Android on-screen button circles */

#if defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#elif defined(__vita__)
#include <vitaGL.h>
#elif defined(__ANDROID__)
#include <GL/gl.h>   /* gl4es: desktop GL on top of OpenGL ES (see ANDROID_PLAN.md) */
#else
#include <GL/gl.h>
#endif
/* Direct GL calls: this code is what the render thread runs. */
#define RQ_NO_REDIRECT
#include "render_queue.h"
#include "render_backend.h"

extern uint64_t win32_perf_counter(void);   /* microseconds (the game's clock: single thread only) */

static FrameParams B;

/* PR #9: the menu backdrop is the FIRST large textured draw in a frame.
 * backdrop_done tracks whether a backdrop has been drawn yet this frame,
 * so a later large draw (the green UI panel) is not mistaken for one.
 * Reset on a full clear (start of a frame) and when a menu opens. */
static int backdrop_done;

void bk_params(const void *p)
{
    const FrameParams *f = (const FrameParams *)p;
    if (f->menu_cover && !B.menu_cover)
        backdrop_done = 0;   /* menu just opened: a new backdrop may be drawn */
    B = *f;
}

/* PR #10 (Issue 4): reset the backdrop flag unconditionally at the start of
 * EVERY frame. bk_params() only runs when FrameParams change (send_params
 * returns early once they are stable), so its menu-open reset fired exactly
 * once and the order rule could never fire again after frame 1 -- the menu
 * background fell back to the centred 4:3 rect (black bars). Called once
 * per presented frame from render_begin_frame() (via the render queue, so
 * it runs on the render thread before the next frame's draws). The resets
 * in bk_params() and bk_clear() are kept (harmless, and they cover the
 * menu-open frame before the first bk_begin_frame). */
void bk_begin_frame(const void *unused)
{
    (void)unused;
    backdrop_done = 0;
}

/* The game image's placement inside the drawable (see render_backend.h). */
void render_backend_viewport(int *x, int *y, int *w, int *h)
{
    *x = B.vp_x;
    *y = B.vp_y;
    *w = B.vp_w;
    *h = B.vp_h;
}

/* State setup and draw-call time (single thread with timing on). */
static uint64_t t_state_us, t_gl_us;

static uint64_t bk_now(void)
{
    return B.timing ? win32_perf_counter() : 0u;
}

void bk_take_timing(uint64_t *state_us, uint64_t *gl_us)
{
    *state_us = t_state_us;
    *gl_us = t_gl_us;
    t_state_us = t_gl_us = 0;
}

/* ---- GL state cache ------------------------------------------------------
 * D3D state is re-applied before every draw. Forwarding redundant calls is
 * cheap on desktop GL but on vitaGL most of them invalidate the generated
 * fixed-function shaders, so only real changes reach GL.
 */
#define CACHE_SLOTS 128
typedef struct CacheSlot {
    uint32_t key;
    int valid;
    uint32_t w[4];   /* the float values' bits */
} CacheSlot;
static CacheSlot cache[CACHE_SLOTS];
static GLenum cur_unit = GL_TEXTURE0, cur_client_unit = GL_TEXTURE0;

/* Changes of the state apply_states sets (capabilities other than texturing,
 * blend/depth/alpha/cull/shading/polygon settings, fog): apply_states is skipped
 * while its inputs and this count are what they were after its last run. */
static uint32_t rs_changes;

static inline int rs_key(uint32_t key)
{
    uint32_t fam = key >> 28;
    return (fam == 1u && (key & 0xFFFFu) != GL_TEXTURE_2D) || fam == 3u || fam == 5u;
}

/* Returns 1 if the value changed (and records it). Called dozens of times per
 * draw with a constant n: inlined, and the values compare as words. */
static inline __attribute__((always_inline)) int cache_set(uint32_t key, const float *v, int n)
{
    uint32_t w[4];
    memcpy(w, v, (size_t)n * sizeof(float));
    uint32_t h = (key * 2654435761u) >> 25;   /* 7 bits */
    for (uint32_t i = 0; i < CACHE_SLOTS; i++) {
        CacheSlot *s = &cache[(h + i) % CACHE_SLOTS];
        if (s->valid && s->key == key) {
            int same = 1;
            for (int k = 0; k < n; k++)
                same &= s->w[k] == w[k];
            if (same)
                return 0;
            for (int k = 0; k < n; k++)
                s->w[k] = w[k];
            rs_changes += (uint32_t)rs_key(key);
            return 1;
        }
        if (!s->valid) {
            s->valid = 1;
            s->key = key;
            for (int k = 0; k < 4; k++)
                s->w[k] = k < n ? w[k] : 0u;
            rs_changes += (uint32_t)rs_key(key);
            return 1;
        }
    }
    rs_changes++;
    return 1;   /* table full: never skip */
}

static uint32_t unit_key(GLenum cap)
{
    /* Per-unit capabilities carry the unit in the high bits. */
    if (cap == GL_TEXTURE_2D)
        return cap | ((uint32_t)(cur_unit - GL_TEXTURE0) << 24);
    if (cap == GL_TEXTURE_COORD_ARRAY)
        return cap | ((uint32_t)(cur_client_unit - GL_TEXTURE0) << 24);
    return cap;
}

/* The capabilities and client arrays set for every draw have their own slots
 * (0 unknown, 1 off, 2 on): no hashing on the way. Others use the cache. */
static uint8_t enable_slots[11], client_slots[6];

static int enable_slot(GLenum cap)
{
    switch (cap) {
    case GL_DEPTH_TEST: return 0;
    case GL_BLEND: return 1;
    case GL_ALPHA_TEST: return 2;
    case GL_CULL_FACE: return 3;
    case GL_FOG: return 4;
    case GL_LIGHTING: return 5;
    case GL_COLOR_MATERIAL: return 6;
    case GL_NORMALIZE: return 7;
    case GL_SCISSOR_TEST: return 8;
    case GL_TEXTURE_2D: return cur_unit == GL_TEXTURE0 ? 9 : cur_unit == GL_TEXTURE1 ? 10 : -1;
    default: return -1;
    }
}

static int client_slot(GLenum cap)
{
    switch (cap) {
    case GL_VERTEX_ARRAY: return 0;
    case GL_NORMAL_ARRAY: return 1;
    case GL_COLOR_ARRAY: return 2;
#if defined(GL_FOG_COORDINATE_ARRAY)
    case GL_FOG_COORDINATE_ARRAY: return 3;
#endif
    case GL_TEXTURE_COORD_ARRAY:
        return cur_client_unit == GL_TEXTURE0 ? 4 : cur_client_unit == GL_TEXTURE1 ? 5 : -1;
    default: return -1;
    }
}

static void c_enable(GLenum cap, int on)
{
    const int slot = enable_slot(cap);
    if (slot >= 0) {
        const uint8_t want = on ? 2u : 1u;
        if (enable_slots[slot] == want)
            return;
        enable_slots[slot] = want;
        rs_changes += cap != GL_TEXTURE_2D;
    } else {
        float v = (float)on;
        if (!cache_set(0x10000000u ^ unit_key(cap), &v, 1))
            return;
    }
    if (on)
        (glEnable)(cap);
    else
        (glDisable)(cap);
}

static void c_client(GLenum cap, int on)
{
    const int slot = client_slot(cap);
    if (slot >= 0) {
        const uint8_t want = on ? 2u : 1u;
        if (client_slots[slot] == want)
            return;
        client_slots[slot] = want;
    } else {
        float v = (float)on;
        if (!cache_set(0x20000000u ^ unit_key(cap), &v, 1))
            return;
    }
    if (on)
        (glEnableClientState)(cap);
    else
        (glDisableClientState)(cap);
}

static void c_blend(GLenum s, GLenum d)
{
    float v[2] = { (float)s, (float)d };
    if (cache_set(0x30000001u, v, 2))
        (glBlendFunc)(s, d);
}

static void c_depthfunc(GLenum f)
{
    float v = (float)f;
    if (cache_set(0x30000002u, &v, 1))
        (glDepthFunc)(f);
}

static void c_depthmask(GLboolean m)
{
    float v = (float)m;
    if (cache_set(0x30000003u, &v, 1))
        (glDepthMask)(m);
}

static void c_alphafunc(GLenum f, GLfloat ref)
{
    float v[2] = { (float)f, ref };
    if (cache_set(0x30000004u, v, 2)) {
        (glAlphaFunc)(f, ref);
#if defined(__vita__)
        /* Audit experiment (diagnostic mode 8): refresh fragment uniforms through
         * glUseProgram(0). Off by default: together with modes 9 and 10 it turned
         * the terrain and sky white. */
        if (B.diag == DIAG_USEPROGRAM)
            glUseProgram(0);
#endif
    }
}

static void c_cullface(GLenum m)
{
    float v = (float)m;
    if (cache_set(0x30000005u, &v, 1))
        (glCullFace)(m);
}

static void c_frontface(GLenum m)
{
    float v = (float)m;
    if (cache_set(0x30000006u, &v, 1))
        (glFrontFace)(m);
}

static void c_shademodel(GLenum m)
{
    float v = (float)m;
    if (cache_set(0x30000007u, &v, 1))
        (glShadeModel)(m);
}

static void c_polygonmode(GLenum face, GLenum m)
{
    float v = (float)m;
    (void)face;
    if (cache_set(0x30000008u, &v, 1))
        (glPolygonMode)(GL_FRONT_AND_BACK, m);
}

static void c_activetexture(GLenum u)
{
    if (u != cur_unit) {
        cur_unit = u;
        (glActiveTexture)(u);
    }
}

static void c_clientactivetexture(GLenum u)
{
    if (u != cur_client_unit) {
        cur_client_unit = u;
        (glClientActiveTexture)(u);
    }
}

/* Combiner setup last sent to each texture unit by apply_stages (see there). */
static struct {
    int valid;
    uint32_t colorop, colorarg1, colorarg2, alphaop, alphaarg1, alphaarg2, factor;
} stage_env[MAX_STAGES];
static int in_stage_env;   /* apply_stages is sending a combiner setup */

static void stage_env_touched(void)
{
    uint32_t u = (uint32_t)(cur_unit - GL_TEXTURE0);
    if (!in_stage_env && u < MAX_STAGES)
        stage_env[u].valid = 0;
}

static void c_texenvi(GLenum target, GLenum pname, GLint value)
{
    stage_env_touched();
    float v = (float)value;
    if (cache_set(0x40000000u ^ ((uint32_t)(cur_unit - GL_TEXTURE0) << 20) ^ pname, &v, 1))
        (glTexEnvi)(target, pname, value);
}

static void c_texenvfv(GLenum target, GLenum pname, const GLfloat *value)
{
    stage_env_touched();
    if (cache_set(0x40000000u ^ ((uint32_t)(cur_unit - GL_TEXTURE0) << 20) ^ pname, value, 4)) {
        GLfloat v[4];   /* vitaGL takes a non-const pointer */
        memcpy(v, value, sizeof(v));
        (glTexEnvfv)(target, pname, v);
#if defined(__vita__)
        if (B.diag == DIAG_USEPROGRAM)
            glUseProgram(0);   /* refresh fragment uniforms (combiner scale/color) */
#endif
    }
}

static void c_fogi(GLenum pname, GLint value)
{
    float v = (float)value;
    if (cache_set(0x50000000u ^ pname, &v, 1))
        (glFogi)(pname, value);
}

static void c_fogf(GLenum pname, GLfloat value)
{
    if (cache_set(0x50000000u ^ pname, &value, 1))
        (glFogf)(pname, value);
}

static void c_fogfv(GLenum pname, const GLfloat *value)
{
    if (cache_set(0x50000000u ^ pname, value, 4))
        (glFogfv)(pname, value);
}

#define glEnable(c) c_enable(c, 1)
#define glDisable(c) c_enable(c, 0)
#define glEnableClientState(c) c_client(c, 1)
#define glDisableClientState(c) c_client(c, 0)
#define glBlendFunc c_blend
#define glDepthFunc c_depthfunc
#define glDepthMask c_depthmask
#define glAlphaFunc c_alphafunc
#define glCullFace c_cullface
#define glFrontFace c_frontface
#define glShadeModel c_shademodel
#define glPolygonMode c_polygonmode
#define glActiveTexture c_activetexture
#define glClientActiveTexture c_clientactivetexture
#define glTexEnvi c_texenvi
#define glTexEnvfv c_texenvfv
#define glFogi c_fogi
#define glFogf c_fogf
#define glFogfv c_fogfv

/* Viewport, depth range and matrices: vitaGL recomputes the MVP (and the normal
 * matrix when lighting) and re-uploads the vertex uniforms after every load, so
 * identical reloads between draws are skipped. All matrix loads must go
 * through c_load_matrix (no glLoadIdentity/glOrtho/glMultMatrix elsewhere). */
static struct {
    int vp_valid, dr_valid, proj_valid, mv_valid, mode_valid;
    GLint vp[4];
    float dr[2];
    float proj[16], mv[16];
    GLenum mode;
} mcache;

static void c_viewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    if (mcache.vp_valid && mcache.vp[0] == x && mcache.vp[1] == y && mcache.vp[2] == w && mcache.vp[3] == h)
        return;
    mcache.vp_valid = 1;
    mcache.vp[0] = x;
    mcache.vp[1] = y;
    mcache.vp[2] = w;
    mcache.vp[3] = h;
    (glViewport)(x, y, w, h);
}

static void c_depthrange(float n, float f)
{
    if (mcache.dr_valid && mcache.dr[0] == n && mcache.dr[1] == f)
        return;
    mcache.dr_valid = 1;
    mcache.dr[0] = n;
    mcache.dr[1] = f;
    (glDepthRange)(n, f);
}

/* 4x4 matrices copied and compared inline: on the Vita memcpy and memset are
 * calls into SceLibKernel, several per draw otherwise. */
typedef struct Mat4 {
    float m[16];
} Mat4;

static inline void mat_copy(float *d, const float *s)
{
    *(Mat4 *)d = *(const Mat4 *)s;
}

static inline int mat_equal(const float *a, const float *b)
{
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    uint32_t diff = 0;
    for (int i = 0; i < 16; i++)
        diff |= x[i] ^ y[i];
    return diff == 0;
}

static void mat_mul(const float *a, const float *b, float *out)
{
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] +
                           a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
    mat_copy(out, r);
}

/* Loads `m` into the projection or modelview matrix; leaves that matrix mode current. */
static void c_load_matrix(GLenum mode, const float *m)
{
    int proj = mode == GL_PROJECTION;
    float *slot = proj ? mcache.proj : mcache.mv;
    int *valid = proj ? &mcache.proj_valid : &mcache.mv_valid;
    if (!mcache.mode_valid || mcache.mode != mode) {
        mcache.mode_valid = 1;
        mcache.mode = mode;
        glMatrixMode(mode);
    }
    if (*valid && mat_equal(slot, m))
        return;
    mat_copy(slot, m);
    *valid = 1;
    glLoadMatrixf(m);
}

/* Column-major glOrtho matrix (computed in double like the GL call). */
static void ortho_matrix(double l, double r, double b, double t, double n, double f, float *m)
{
    memset(m, 0, 16 * sizeof(float));
    m[0] = (float)(2.0 / (r - l));
    m[5] = (float)(2.0 / (t - b));
    m[10] = (float)(-2.0 / (f - n));
    m[12] = (float)(-(r + l) / (r - l));
    m[13] = (float)(-(t + b) / (t - b));
    m[14] = (float)(-(f + n) / (f - n));
    m[15] = 1.0f;
}

static const float identity_matrix[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

/* Current color (vitaGL re-uploads fragment uniforms on every change). GL leaves
 * the current color undefined after a draw with a color array, so such draws
 * reset the cache (color_cache_valid = 0). */
static float color_cache[4];
static int color_cache_valid;

static void c_color(float r, float g, float b, float a)
{
    if (color_cache_valid && color_cache[0] == r && color_cache[1] == g && color_cache[2] == b && color_cache[3] == a)
        return;
    color_cache_valid = 1;
    color_cache[0] = r;
    color_cache[1] = g;
    color_cache[2] = b;
    color_cache[3] = a;
    (glColor4f)(r, g, b, a);
}
#define glColor4f c_color

/* Paint the area outside the game image black (glClear alone is not reliable
 * outside the viewport on vitaGL). */
void bk_bars(const void *unused)
{
    (void)unused;
    if (B.vp_w == B.fb_w && B.vp_h == B.fb_h)
        return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glActiveTexture(GL_TEXTURE1);
    glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_TEXTURE_2D);
    c_viewport(0, 0, B.fb_w, B.fb_h);
    float m[16];
    ortho_matrix(0, B.fb_w, 0, B.fb_h, -1, 1, m);
    c_load_matrix(GL_PROJECTION, m);
    c_load_matrix(GL_MODELVIEW, identity_matrix);
    c_color(0, 0, 0, 1);
    float x0 = (float)B.vp_x, x1 = (float)(B.vp_x + B.vp_w), y0 = (float)B.vp_y, y1 = (float)(B.vp_y + B.vp_h);
    float w = (float)B.fb_w, h = (float)B.fb_h;
    const float quads[4][4] = { { 0, 0, x0, h }, { x1, 0, w, h }, { 0, 0, w, y0 }, { 0, y1, w, h } };
    glBegin(GL_QUADS);
    for (int i = 0; i < 4; i++) {
        glVertex2f(quads[i][0], quads[i][1]);
        glVertex2f(quads[i][2], quads[i][1]);
        glVertex2f(quads[i][2], quads[i][3]);
        glVertex2f(quads[i][0], quads[i][3]);
    }
    glEnd();
}

void bk_init(const void *unused)
{
    (void)unused;
    bk_invalidate_state();
    c_viewport(0, 0, B.fb_w, B.fb_h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

/* Game pixel rectangle -> GL window rectangle (y up). Every 3D draw asks for the
 * same rectangle: the last result is kept (the 64-bit divisions are library
 * calls on the Vita). */
static void to_fb(int32_t x, int32_t y, int32_t w, int32_t h, GLint *ox, GLint *oy, GLsizei *ow, GLsizei *oh)
{
    static int32_t key[10], out[4];
    static int valid;
    const int32_t k[10] = { x, y, w, h, B.vp_x, B.vp_y, B.vp_w, B.vp_h, B.rt_w, B.rt_h };
    int same = valid;
    for (int i = 0; i < 10; i++)
        same &= k[i] == key[i];
    if (same) {
        *ox = out[0];
        *oy = out[1];
        *ow = out[2];
        *oh = out[3];
        return;
    }
    int32_t x0 = (int32_t)((int64_t)x * B.vp_w / B.rt_w);
    int32_t x1 = (int32_t)((int64_t)(x + w) * B.vp_w / B.rt_w);
    int32_t y0 = (int32_t)((int64_t)y * B.vp_h / B.rt_h);
    int32_t y1 = (int32_t)((int64_t)(y + h) * B.vp_h / B.rt_h);
    *ox = B.vp_x + x0;
    *oy = B.vp_y + B.vp_h - y1;
    *ow = x1 - x0;
    *oh = y1 - y0;
    for (int i = 0; i < 10; i++)
        key[i] = k[i];
    out[0] = *ox;
    out[1] = *oy;
    out[2] = *ow;
    out[3] = *oh;
    valid = 1;
}

static int use_z_remap(void)
{
    return B.z_remap != (B.diag == DIAG_FLIP_ZREMAP);
}

/* Depth range for clip z in D3D form ([0,w]): GL maps NDC [-1,1] to [n,f], so
 * NDC [0,1] lands on [minz,maxz] with n = 2 minz - maxz. */
static void d3d_depth_range(float minz, float maxz)
{
    c_depthrange(2.0f * minz - maxz, maxz);
}

/* Orthographic projection over the whole render target in D3D pixel coordinates.
 * D3D samples pixel centers at integer coordinates, GL at +0.5, so the image is
 * moved by half a pixel. When the game image is scaled up, though, every window
 * pixel samples the texture, not just the game pixel's center: a point-sampled
 * texture mapped one texel per pixel (font glyphs) then shows half a texel of the
 * neighbouring glyph along the edges. Such draws (texel_snap) skip the offset, so
 * each game pixel covers exactly one texel; they end up half a game pixel lower
 * and to the right. */
/* Fit the render target's aspect inside the viewport (vx,vy,vw,vh),
 * centred, into (*ox,*oy,*ow,*oh). The 2D rect: menus and the HUD keep
 * the target's proportions instead of stretching. */
static void fit_2d_rect(int vx, int vy, int vw, int vh, int *ox, int *oy, int *ow, int *oh)
{
    int w = vw, h = vh, x = vx, y = vy;
    if (B.rt_w > 0 && B.rt_h > 0 && (int64_t)B.rt_w * vh != (int64_t)B.rt_h * vw) {
        if ((int64_t)vw * B.rt_h > (int64_t)vh * B.rt_w) {
            /* Viewport wider than the target: height limits. */
            w = (int)((int64_t)vh * B.rt_w / B.rt_h);
            x = vx + (vw - w) / 2;
        } else {
            /* Viewport taller than the target: width limits. */
            h = (int)((int64_t)vw * B.rt_h / B.rt_w);
            y = vy + (vh - h) / 2;
        }
    }
    *ox = x;
    *oy = y;
    *ow = w;
    *oh = h;
}

/* The 2D rect for a viewport, in GL window coordinates (y up) -- the same
 * centred aspect-preserving rect load_screen_ortho draws in. The platform
 * inverts this mapping so a tap lands on the menu item it covers. */
void render_backend_2d_rect(int vx, int vy, int vw, int vh, int *x, int *y, int *w, int *h)
{
    fit_2d_rect(vx, vy, vw, vh, x, y, w, h);
}

/* PR #11 (Issue 4): is this texture exactly the render-target size?
 * A full-screen menu picture (mainmenu.pic) is 640x480 = the game's
 * render target. render_tex_size() reads the size recorded when the
 * texture was created (render_gl.c). */
static int tex_is_fullscreen(GLuint tex)
{
    int w = 0, h = 0;
    if (!render_tex_size(tex, &w, &h))
        return 0;
    return B.rt_w > 0 && B.rt_h > 0 && w == B.rt_w && h == B.rt_h;
}

/* Does this pre-transformed draw cover (approximately) the whole render
 * target? That is the menu backdrop / full-screen 2D image: it is drawn
 * stretched to fill the screen (Ray's menu trick), while the UI box and
 * HUD keep the centred aspect-preserving rect. The vertex positions are
 * pre-transformed (x/w, y/w, z/w, 1/w), so the screen point is p[0]/p[3],
 * p[1]/p[3]. On Android the arrays are client memory (A.vbo == 0); a
 * buffer-object draw cannot be read here and is never a backdrop. */
static int draw_is_full_target(const DrawCmd *d)
{
    if (!d->L.pretransformed || d->A.vbo != 0 || d->L.pos_size != 4 || d->nv == 0 || !d->A.pos)
        return 0;
    if (B.rt_w <= 0 || B.rt_h <= 0)
        return 0;
    float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
    int stride = d->A.stride > 0 ? d->A.stride : (int)(4 * sizeof(float));
    const char *base = (const char *)d->A.pos;
    for (uint32_t i = 0; i < d->nv; i++) {
        const float *p = (const float *)(base + (size_t)i * (size_t)stride);
        float w = p[3];
        if (w == 0.0f)
            continue;
        float x = p[0] / w, y = p[1] / w;
        if (x < min_x)
            min_x = x;
        if (x > max_x)
            max_x = x;
        if (y < min_y)
            min_y = y;
        if (y > max_y)
            max_y = y;
    }
    if (min_x > max_x)
        return 0;
    /* Within a few game pixels of every edge. */
    /* Game fullscreen quads can land a few raster pixels inside the logical
     * edge because of half-pixel conventions, and the menu backdrop itself
     * can be drawn slightly inset. Keep a 5% tolerance so a backdrop that
     * does not span the target to the pixel still covers the phone
     * framebuffer instead of falling back to the centred 4:3 rect (black
     * bars). World geometry is protected from this by apply_transforms,
     * which never treats a perspective-projected draw as a backdrop. */
    float edge_x = (float)B.rt_w * 0.05f;
    float edge_y = (float)B.rt_h * 0.05f;
    int done_entry = backdrop_done;
    int result = 0;
    if (min_x <= edge_x && max_x >= (float)B.rt_w - edge_x && min_y <= edge_y &&
        max_y >= (float)B.rt_h - edge_y) {
        backdrop_done = 1;
        result = 1;
    } else if (B.menu_cover && d->stage[0].tex != 0 &&
               tex_is_fullscreen(d->stage[0].tex)) {
        /* PR #11 (Issue 4): backdrop by TEXTURE, not by order. A draw whose
         * texture is exactly the render-target size (640x480) is a
         * full-screen menu picture (mainmenu.pic), whatever else was drawn
         * first -- the order rule is a race the background can lose (some
         * other large textured draw steals the backdrop slot, and the
         * edge-exact test cannot save it because the background is inset
         * by more than 5%). This is deterministic and does not depend on
         * draw order. */
        backdrop_done = 1;
        result = 1;
    } else if (B.menu_cover && !backdrop_done && d->stage[0].tex != 0 &&
               (max_x - min_x) >= (float)B.rt_w * 0.5f &&
               (max_y - min_y) >= (float)B.rt_h * 0.5f) {
        /* PR #9: the backdrop is the FIRST large TEXTURED draw in a frame
         * (draw order + texture, not size alone). Kept as a fallback for
         * other menu pictures whose texture is not the render-target
         * size. */
        backdrop_done = 1;
        result = 1;
    }
    /* PR #11 (Issue 4): diagnostic -- log the first large textured draws
     * in a menu frame (first 24 per launch) with their rect, texture,
     * texture size, format and classification, so the next logcat names
     * the backdrop draw and, if the order rule was the problem, the draw
     * that stole the slot. Grep logcat for "backdrop?". */
    if (B.menu_cover && d->stage[0].tex != 0 &&
        (max_x - min_x) >= (float)B.rt_w * 0.5f &&
        (max_y - min_y) >= (float)B.rt_h * 0.5f) {
        static int backdrop_diag_logged;
        if (backdrop_diag_logged < 24) {
            backdrop_diag_logged++;
            int tw = 0, th = 0;
            render_tex_size(d->stage[0].tex, &tw, &th);
            rt_log("igi: backdrop? rect=(%.0f,%.0f)-(%.0f,%.0f) tex=%u texsize=%dx%d pre=%d vbo=%u ps=%d done=%d -> %d\n",
                   min_x, min_y, max_x, max_y, d->stage[0].tex, tw, th,
                   d->L.pretransformed, d->A.vbo, d->L.pos_size, done_entry, result);
        }
    }
    return result;
}

/* Are all valid RHW values (p[3]) CONSTANT (within a small relative
 * tolerance of each other)? A flat 2D panel (menu/HUD) has constant RHW
 * -- whatever its value. The pause menu's RHW is constant but NOT ~1.0,
 * which is why PR #8's RHW-is-one test (constant AND ~1.0) failed to
 * catch it. World geometry has RHW = 1/z, which varies across the mesh.
 * (PR #9: constant RHW = flat 2D, varying RHW = 3D world.) */
static int draw_rhw_is_constant(const DrawCmd *d)
{
    if (!d->A.pos || d->nv < 3)
        return 0;
    int stride = d->A.stride > 0 ? d->A.stride : (int)(4 * sizeof(float));
    const char *base = (const char *)d->A.pos;
    float first_rhw = 0.0f;
    unsigned valid = 0;
    for (uint32_t i = 0; i < d->nv; i++) {
        const float *p = (const float *)(base + (size_t)i * (size_t)stride);
        float rhw = p[3];
        if (!isfinite(rhw) || rhw <= 0.0f)
            continue;
        if (valid == 0)
            first_rhw = rhw;
        else if (fabsf(rhw - first_rhw) > 0.01f * fmaxf(fabsf(first_rhw), 1e-4f))
            return 0;   /* varies -> not constant */
        valid++;
    }
    return valid >= 3;
}

/* The original game CPU-projects terrain and a few world meshes into
 * pre-transformed vertices. The game leaves its perspective matrix active for
 * those draws; menu/HUD passes switch to an orthographic projection. World
 * draws must share the full phone viewport with the ordinary perspective path,
 * or terrain and objects slide apart during camera motion.
 *
 * Classify from the projection matrix the draw was recorded with
 * (DrawCmd.proj, the game's own matrix at record time), NOT from RHW
 * variation: a perspective matrix has M[2][3]==1, M[3][3]==0 (the same test
 * apply_transforms uses for the FOV widening); an orthographic matrix has
 * M[2][3]==0, M[3][3]==1. This is deterministic — it cannot misclassify a
 * flat or distant world surface, whose RHW barely varies and which the old
 * RHW heuristic (0.0005 absolute floor) therefore read as a 2D widget and
 * drew in the centred 4:3 rect, tearing the world apart. The RHW test is
 * kept only as a fallback for a degenerate/identity projection matrix. */
static int draw_is_perspective_projected(const DrawCmd *d)
{
    if (!d->L.pretransformed || d->A.vbo != 0 || d->L.pos_size != 4 || d->nv < 3 || !d->A.pos)
        return 0;
    /* Perspective projection recorded with this draw: world geometry --
     * EXCEPT a 2D pass drawn with the perspective matrix still active.
     * The game draws TL (pre-transformed) vertices without switching to
     * ortho, so a menu drawn over the 3D world (the in-game pause menu)
     * records a perspective matrix even though its vertices are screen
     * space. A flat 2D panel has CONSTANT RHW (whatever its value); world
     * geometry has RHW = 1/z, which varies across the mesh. So a
     * perspective-matrix draw whose RHW is constant is 2D, not world.
     * (PR #9: PR #8 tested constant AND ~1.0, but the pause menu's RHW
     * is constant and NOT ~1.0, so it was still misclassified as world
     * and drawn stretched. Edge case: a flat world surface at a fixed
     * depth also has constant RHW and would be drawn in the centred rect
     * for that frame -- transient and rare, versus the pause menu being
     * permanently stretched.) */
    if (fabsf(d->proj[11] - 1.0f) < 0.001f && fabsf(d->proj[15]) < 0.001f) {
        /* PR #10 (Issue 3a): a perspective-matrix draw during a cutscene
         * (ui_state 16) or gameplay (ui_state 9) IS world geometry by
         * definition -- return world WITHOUT consulting RHW constancy. The
         * constant-RHW test misclassified flat/distant cutscene geometry
         * (RHW varies <1%) as 2D and routed it to the centred 4:3 rect
         * while neighbouring world draws used the full framebuffer -- the
         * PR #7 tearing pattern, reintroduced by PR #9's RHW gate. Only
         * when a menu screen is open (any other ui_state) may a
         * constant-RHW perspective draw be the pause menu (2D). */
        if (B.ui_state == 16 || B.ui_state == 9)
            return 1;
        if (draw_rhw_is_constant(d))
            return 0;
        return 1;
    }
    /* Orthographic projection recorded with this draw: 2D menu/HUD. */
    if (fabsf(d->proj[11]) < 0.001f && fabsf(d->proj[15] - 1.0f) < 0.001f)
        return 0;
    /* Degenerate projection (identity / unset): fall back to RHW variation,
     * with a RELATIVE tolerance so distant geometry (small RHW) still counts.
     * Constant RHW = a flat 2D panel (menu/HUD), varying RHW = world. */
    int stride = d->A.stride > 0 ? d->A.stride : (int)(4 * sizeof(float));
    const char *base = (const char *)d->A.pos;
    float first_rhw = 0.0f;
    unsigned valid = 0, varied = 0;
    for (uint32_t i = 0; i < d->nv; i++) {
        const float *p = (const float *)(base + (size_t)i * (size_t)stride);
        float rhw = p[3];
        if (!isfinite(rhw) || rhw <= 0.0f)
            continue;
        if (valid == 0)
            first_rhw = rhw;
        else if (fabsf(rhw - first_rhw) > 1e-3f * fmaxf(fabsf(first_rhw), 1e-4f))
            varied++;
        valid++;
    }
    if (valid >= 3 && varied * 2u >= valid)
        return 1;
    return 0;
}

/* PR #10 (Issue 2): is this small game-space rect the menu cursor sprite?
 * The cursor is a small textured quad drawn at the game's cursor position.
 * When a menu is up on Android, the backend skips it so no cursor is
 * visible -- the touch path no longer steers it (direct activation) and
 * the D-pad only needs its POSITION (for the highlight), not the sprite.
 * Bound: <= 32x32 game px, rect contains the cursor position. The bound
 * is a first approximation (the cursor's exact size is not proven from
 * code); if the device test shows the cursor is still visible, the sprite
 * is larger than 32 px or not at the cursor position -- log the small
 * draws near the cursor for one menu frame to identify it. If a small UI
 * icon disappears, the bound is too loose -- tighten it to the cursor's
 * exact size from the log. The menu-up gate uses B.ui_state (a menu
 * state), not the cursor position, so (0,0) when no menu is up cannot
 * suppress a draw at the top-left corner. */
static int rect_is_cursor_sprite(float min_x, float max_x, float min_y, float max_y)
{
#if !defined(__ANDROID__)
    (void)min_x;
    (void)max_x;
    (void)min_y;
    (void)max_y;
    return 0;
#else
    if (B.ui_state == 9 || B.ui_state == 16 || B.ui_state == -1)
        return 0;   /* gameplay, cutscene, or no UI -- the cursor only exists in menus */
    if ((max_x - min_x) > 32.0f || (max_y - min_y) > 32.0f)
        return 0;
    return B.cursor_x >= min_x && B.cursor_x <= max_x && B.cursor_y >= min_y && B.cursor_y <= max_y;
#endif
}

/* Is this pre-transformed draw the menu cursor sprite? The draw's screen
 * rect is computed from its vertices (like draw_is_full_target). Only
 * client-memory textured quads are candidates (the cursor is a textured
 * sprite; a VBO draw cannot be read here and is never the cursor). */
static int draw_is_cursor_sprite(const DrawCmd *d)
{
    if (!d->L.pretransformed || d->A.vbo != 0 || d->L.pos_size != 4 || d->nv == 0 || !d->A.pos)
        return 0;
    if (d->stage[0].tex == 0)
        return 0;
    float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
    int stride = d->A.stride > 0 ? d->A.stride : (int)(4 * sizeof(float));
    const char *base = (const char *)d->A.pos;
    for (uint32_t i = 0; i < d->nv; i++) {
        const float *p = (const float *)(base + (size_t)i * (size_t)stride);
        float w = p[3];
        if (w == 0.0f)
            continue;
        float x = p[0] / w, y = p[1] / w;
        if (x < min_x)
            min_x = x;
        if (x > max_x)
            max_x = x;
        if (y < min_y)
            min_y = y;
        if (y > max_y)
            max_y = y;
    }
    if (min_x > max_x)
        return 0;
    return rect_is_cursor_sprite(min_x, max_x, min_y, max_y);
}

static void load_screen_ortho_mode(int texel_snap, int full, int perspective_projected)
{
    /* 2D (menus, HUD) keeps the render target's aspect -- except a draw
     * that covers the whole target (the menu backdrop / scenery image),
     * which is stretched to fill the screen instead (Ray's menu trick:
     * the background fills the screen with no black bars, while the
     * centre UI box keeps its proportions). The 3D world is unaffected --
     * it never goes through here (its perspective FOV fix in
     * apply_transforms is untouched) -- and the touch buttons use their
     * own full-framebuffer viewport in bk_buttons. When the viewport
     * already matches the target aspect (4:3 pillarbox), the rect is the
     * full viewport either way. */
    int vw = B.vp_w, vh = B.vp_h;
    int vx = B.vp_x, vy = B.vp_y;
#if defined(__ANDROID__)
    if (perspective_projected && B.fb_w > 0 && B.fb_h > 0) {
        vx = vy = 0;
        vw = B.fb_w;
        vh = B.fb_h;
    }
    /* Full-target scenery (not menu widgets) covers the actual phone panel.
     * Use the framebuffer viewport and crop the 4:3 source vertically or
     * horizontally as needed, preserving its pixels instead of stretching it
     * or leaving the frame's side bars exposed. */
    int cover = 0;
    if (full && B.fb_w > 0 && B.fb_h > 0) {
        vx = vy = 0;
        vw = B.fb_w;
        vh = B.fb_h;
        cover = 1;
    }
#endif
    if (!full && !perspective_projected)
        fit_2d_rect(B.vp_x, B.vp_y, B.vp_w, B.vp_h, &vx, &vy, &vw, &vh);
    c_viewport(vx, vy, vw, vh);
    double off = texel_snap && (vw != B.rt_w || vh != B.rt_h) ? 0.0 : 0.5;
    float m[16];
#if defined(__ANDROID__)
    if (cover && B.rt_w > 0 && B.rt_h > 0) {
        double l = 0.0, r = B.rt_w, b = B.rt_h, t = 0.0;
        if ((int64_t)B.fb_w * B.rt_h > (int64_t)B.fb_h * B.rt_w) {
            double visible_h = (double)B.rt_w * B.fb_h / B.fb_w;
            double crop = (B.rt_h - visible_h) * 0.5;
            b = B.rt_h - crop;
            t = crop;
        } else {
            double visible_w = (double)B.rt_h * B.fb_w / B.fb_h;
            double crop = (B.rt_w - visible_w) * 0.5;
            l = crop;
            r = B.rt_w - crop;
        }
        ortho_matrix(l - off, r - off, b - off, t - off, 0.0, -1.0, m);
    } else
#endif
    ortho_matrix(-off, B.rt_w - off, B.rt_h - off, -off, 0.0, -1.0, m);
    if (use_z_remap()) {
        c_depthrange(0.0f, 1.0f);
    } else {
        m[10] = 1.0f;   /* clip z = screen z */
        m[14] = 0.0f;
        d3d_depth_range(0.0f, 1.0f);
    }
    c_load_matrix(GL_PROJECTION, m);
    c_load_matrix(GL_MODELVIEW, identity_matrix);
}

/* PR #10 (Issue 1): HUD re-anchor. Set the viewport to the full drawable
 * and an ortho that maps a gameplay HUD draw's CENTRE with the full-screen
 * factors (cx * fb_w/rt_w, cy * fb_h/rt_h) while the draw itself is
 * rendered at uniform scale (fb_h/rt_h, e.g. 2.25x on 2400x1080). The
 * crosshair (game centre 320,240) lands at the exact screen centre;
 * health (bottom-left) and ammo (bottom-right) land at the screen's
 * corners. Sprites stay undistorted (uniform size) but use the full
 * screen width -- the centred 4:3 rect inset them by 480 px on each side,
 * which is why the HUD looked small after PR #9 stopped stretching it.
 * The mapping is a single linear ortho per draw: x_screen = s*game_x + b,
 * where s = fb_h/rt_h and b = cx*(fb_w/rt_w - s). y is unchanged (the
 * centred rect is already full height). Only for gameplay (menu_cover ==
 * 0); menu draws keep the centred rect. texel_snap is the same
 * half-pixel rule as load_screen_ortho_mode (font glyphs use 0).
 * NOTE: a draw whose centre is the game centre (320) is UNCHANGED by this
 * mapping (it is already centred) -- full-screen overlays (damage flash,
 * letterbox) are not moved, only off-centre HUD elements are. */
static void load_hud_ortho(float cx_game, int texel_snap)
{
    float s = (float)B.fb_h / (float)B.rt_h;            /* uniform scale, e.g. 2.25 */
    float b = cx_game * ((float)B.fb_w / (float)B.rt_w - s);
    float l = -b / s;
    float r = l + (float)B.fb_w / s;
    double off = texel_snap ? 0.0 : 0.5;
    c_viewport(0, 0, B.fb_w, B.fb_h);
    float m[16];
    ortho_matrix(l - off, r - off, (float)B.rt_h - off, -off, 0.0, -1.0, m);
    if (use_z_remap()) {
        c_depthrange(0.0f, 1.0f);
    } else {
        m[10] = 1.0f;
        m[14] = 0.0f;
        d3d_depth_range(0.0f, 1.0f);
    }
    c_load_matrix(GL_PROJECTION, m);
    c_load_matrix(GL_MODELVIEW, identity_matrix);
}

/* The x-centre of a pre-transformed draw in game coords, or -1 if the
 * vertices cannot be read (VBO draw, no CPU pointer). Used by the HUD
 * re-anchor in apply_transforms. */
static float draw_centre_x(const DrawCmd *d)
{
    if (d->A.vbo != 0 || d->L.pos_size != 4 || d->nv == 0 || !d->A.pos)
        return -1.0f;
    float min_x = 1e9f, max_x = -1e9f;
    int stride = d->A.stride > 0 ? d->A.stride : (int)(4 * sizeof(float));
    const char *base = (const char *)d->A.pos;
    for (uint32_t i = 0; i < d->nv; i++) {
        const float *p = (const float *)(base + (size_t)i * (size_t)stride);
        float w = p[3];
        if (w == 0.0f)
            continue;
        float x = p[0] / w;
        if (x < min_x)
            min_x = x;
        if (x > max_x)
            max_x = x;
    }
    if (min_x > max_x)
        return -1.0f;
    return (min_x + max_x) * 0.5f;
}

void bk_clear(const void *p)
{
    const ClearCmd *c = p;
    /* PR #9: a full-target clear starts a new frame -- a new backdrop may
     * be drawn. (The size rule in draw_is_full_target / bk_quad only
     * treats the FIRST large textured draw as the backdrop.) */
    for (uint32_t i = 0; i < c->n; i++) {
        if (c->r[i].full) {
            backdrop_done = 0;
            break;
        }
    }
    if (c->mask & GL_COLOR_BUFFER_BIT) {
        glClearColor(c->color[0], c->color[1], c->color[2], c->color[3]);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    if (c->mask & GL_DEPTH_BUFFER_BIT) {
        glClearDepth(c->z);
        glDepthMask(GL_TRUE);
    }
    /* vitaGL emulates the scissor by drawing a full-screen quad that obeys the
     * current depth state, so scissoring must never happen with depth writes on
     * unless depth is being cleared anyway, and is skipped for full clears. */
    for (uint32_t i = 0; i < c->n; i++) {
        if (c->r[i].full) {
            glDisable(GL_SCISSOR_TEST);
            glClear(c->mask);
            continue;
        }
        if (c->restore_mask)
            glDepthMask(GL_FALSE);
        glEnable(GL_SCISSOR_TEST);
        glScissor(c->r[i].x, c->r[i].y, c->r[i].w, c->r[i].h);
        glClear(c->mask);
        glDisable(GL_SCISSOR_TEST);
    }
    /* Depth mask is re-applied from the render state on the next draw. */
}

/* ---- 2D ----------------------------------------------------------------- */

static int blit_tex_w, blit_tex_h;

void bk_quad(const void *p)
{
    const QuadCmd *q = p;
    /* PR #10 (Issue 2): suppress the cursor sprite if this blit is it
     * (a small blit at the cursor position in a menu). The cursor is a
     * D3D draw, not a blit, so this rarely fires -- it is here for
     * completeness, matching bk_draw. */
    if (rect_is_cursor_sprite((float)q->dr.l, (float)q->dr.r, (float)q->dr.t, (float)q->dr.b))
        return;
    const int w = q->w, h = q->h;
    glBindTexture(GL_TEXTURE_2D, rq_tex_name(q->tex));
#if defined(__vita__)
    /* vitaGL's glTexSubImage2D writes in place while earlier draws of this frame are
     * still queued on the GPU; a full glTexImage2D gets fresh storage. */
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, q->px);
    blit_tex_w = w;
    blit_tex_h = h;
#else
    if (w != blit_tex_w || h != blit_tex_h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, q->px);
        blit_tex_w = w;
        blit_tex_h = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, q->px);
    }
#endif
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glActiveTexture(GL_TEXTURE1);
    glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDisable(GL_SCISSOR_TEST);
    if (q->blend) {
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(GL_GREATER, 0.0f);
    } else {
        glDisable(GL_ALPHA_TEST);
    }
    glDisable(GL_BLEND);
    /* PR #9: a blit is a backdrop (full-screen) ONLY when a menu is open
     * (B.menu_cover) AND it is the backdrop by the Issue-1 rule
     * (edge-exact, or large + first this frame). During gameplay
     * (menu_cover == 0) a blit is NEVER a backdrop -- the crosshair/HUD
     * blits must use the centred aspect-preserving rect, not the full
     * framebuffer, or they stretch ~1.67x (Issue 6). A blit is always
     * textured, so only the order test matters here. When a blit is a
     * backdrop, backdrop_done is set so later large draws are not. */
    int edge_x = (int)((float)B.rt_w * 0.05f);
    int edge_y = (int)((float)B.rt_h * 0.05f);
    int blit_full = 0;
    int done_entry = backdrop_done;
    if (B.menu_cover) {
        if ((q->dr.l <= edge_x && q->dr.t <= edge_y &&
             q->dr.r >= B.rt_w - edge_x && q->dr.b >= B.rt_h - edge_y) ||
            /* PR #11 (Issue 4): backdrop by TEXTURE -- a blit whose source
             * image is exactly the render-target size (640x480) is a
             * full-screen menu picture (mainmenu.pic), whatever else was
             * drawn first. q->w/q->h are the source image dimensions. */
            (q->w == B.rt_w && q->h == B.rt_h) ||
            (!backdrop_done && (q->dr.r - q->dr.l) >= B.rt_w / 2 &&
             (q->dr.b - q->dr.t) >= B.rt_h / 2)) {
            blit_full = 1;
            backdrop_done = 1;
        }
    }
    /* PR #11 (Issue 4): diagnostic -- log large blits in a menu (first 24
     * per launch) so the next logcat names the backdrop blit. Grep
     * logcat for "backdrop?". */
    if (B.menu_cover && (q->dr.r - q->dr.l) >= B.rt_w / 2 &&
        (q->dr.b - q->dr.t) >= B.rt_h / 2) {
        static int blit_diag_logged;
        if (blit_diag_logged < 24) {
            blit_diag_logged++;
            rt_log("igi: backdrop? blit rect=(%d,%d)-(%d,%d) imgsize=%dx%d done=%d -> %d\n",
                   q->dr.l, q->dr.t, q->dr.r, q->dr.b, q->w, q->h, done_entry, blit_full);
        }
    }
    if (!B.menu_cover) {
        /* PR #10 (Issue 1): gameplay blits are re-anchored (see
         * load_hud_ortho) -- full-width centre mapping at uniform scale,
         * instead of the centred rect. The crosshair lands at the exact
         * screen centre; health/ammo at the corners. Menu blits keep the
         * centred-rect / backdrop path below. */
        float cx = (float)(q->dr.l + q->dr.r) * 0.5f;
        load_hud_ortho(cx, 0);
    } else {
        load_screen_ortho_mode(0, blit_full, 0);
        float m[16];
        ortho_matrix(0, B.rt_w, B.rt_h, 0, -1, 1, m);
        c_load_matrix(GL_PROJECTION, m);
    }
    const Rect *sr = &q->sr, *dr = &q->dr;
    float u0 = (float)sr->l / (float)w, u1 = (float)sr->r / (float)w;
    float v0 = (float)sr->t / (float)h, v1 = (float)sr->b / (float)h;
    glBegin(GL_QUADS);
    glTexCoord2f(u0, v0);
    glVertex2f((float)dr->l, (float)dr->t);
    glTexCoord2f(u1, v0);
    glVertex2f((float)dr->r, (float)dr->t);
    glTexCoord2f(u1, v1);
    glVertex2f((float)dr->r, (float)dr->b);
    glTexCoord2f(u0, v1);
    glVertex2f((float)dr->l, (float)dr->b);
    glEnd();
}

/* ---- 3D state ----------------------------------------------------------- */

static GLenum gl_blend(uint32_t b)
{
    switch (b) {
    case 1: return GL_ZERO;
    case 2: return GL_ONE;
    case 3: return GL_SRC_COLOR;
    case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA;
    case 6: return GL_ONE_MINUS_SRC_ALPHA;
    case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR;
    case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE;
    default: return GL_ONE;
    }
}

static GLenum gl_cmp(uint32_t f)
{
    switch (f) {
    case 1: return GL_NEVER;
    case 2: return GL_LESS;
    case 3: return GL_EQUAL;
    case 4: return GL_LEQUAL;
    case 5: return GL_GREATER;
    case 6: return GL_NOTEQUAL;
    case 7: return GL_GEQUAL;
    default: return GL_ALWAYS;
    }
}

static void color4(uint32_t argb, float *out)
{
    out[0] = ((argb >> 16) & 0xFFu) / 255.0f;
    out[1] = ((argb >> 8) & 0xFFu) / 255.0f;
    out[2] = (argb & 0xFFu) / 255.0f;
    out[3] = (argb >> 24) / 255.0f;
}

/* D3DTA_* -> GL combiner source/operand. */
static void ta_to_gl(uint32_t ta, int alpha, GLenum *src, GLenum *op)
{
    switch (ta & 0xFu) {
    case 0: *src = GL_PRIMARY_COLOR; break;
    case 1: *src = GL_PREVIOUS; break;
    case 2: *src = GL_TEXTURE; break;
    case 3: *src = GL_CONSTANT; break;
    default: *src = GL_PRIMARY_COLOR; break;   /* SPECULAR: not supported as a combiner input */
    }
    int comp = (ta & 0x10u) != 0;
    int rep = (ta & 0x20u) != 0 || alpha;
    if (rep)
        *op = comp ? GL_ONE_MINUS_SRC_ALPHA : GL_SRC_ALPHA;
    else
        *op = comp ? GL_ONE_MINUS_SRC_COLOR : GL_SRC_COLOR;
}

static void setup_combiner(int alpha, uint32_t op, uint32_t a1, uint32_t a2)
{
    GLenum combine = alpha ? GL_COMBINE_ALPHA : GL_COMBINE_RGB;
    GLenum src0 = alpha ? GL_SRC0_ALPHA : GL_SRC0_RGB, src1 = alpha ? GL_SRC1_ALPHA : GL_SRC1_RGB;
    GLenum src2 = alpha ? GL_SRC2_ALPHA : GL_SRC2_RGB;
    GLenum op0 = alpha ? GL_OPERAND0_ALPHA : GL_OPERAND0_RGB, op1 = alpha ? GL_OPERAND1_ALPHA : GL_OPERAND1_RGB;
    GLenum op2 = alpha ? GL_OPERAND2_ALPHA : GL_OPERAND2_RGB;
    GLenum scale = alpha ? GL_ALPHA_SCALE : GL_RGB_SCALE;
    GLenum s, o;
    GLenum mode = GL_MODULATE;
    float sc = 1.0f;
    uint32_t first = a1, second = a2;
    switch (op) {
    case 2: mode = GL_REPLACE; break;
    case 3: mode = GL_REPLACE; first = a2; break;
    case 4: mode = GL_MODULATE; break;
    case 5: mode = GL_MODULATE; sc = 2.0f; break;
    case 6: mode = GL_MODULATE; sc = 4.0f; break;
    case 7: mode = GL_ADD; break;
    case 8: mode = GL_ADD_SIGNED; break;
    case 9: mode = GL_ADD_SIGNED; sc = 2.0f; break;
    case 10: mode = GL_SUBTRACT; break;
    case 12: case 13: case 14: case 16:
        mode = GL_INTERPOLATE;
        break;
    default: mode = GL_MODULATE; break;
    }
    glTexEnvi(GL_TEXTURE_ENV, combine, (GLint)mode);
    ta_to_gl(first, alpha, &s, &o);
    glTexEnvi(GL_TEXTURE_ENV, src0, (GLint)s);
    glTexEnvi(GL_TEXTURE_ENV, op0, (GLint)o);
    ta_to_gl(second, alpha, &s, &o);
    glTexEnvi(GL_TEXTURE_ENV, src1, (GLint)s);
    glTexEnvi(GL_TEXTURE_ENV, op1, (GLint)o);
    if (mode == GL_INTERPOLATE) {
        GLenum is = op == 12 ? GL_PRIMARY_COLOR : op == 13 ? GL_TEXTURE : op == 14 ? GL_CONSTANT : GL_PREVIOUS;
        glTexEnvi(GL_TEXTURE_ENV, src2, (GLint)is);
        glTexEnvi(GL_TEXTURE_ENV, op2, GL_SRC_ALPHA);
    }
    /* glTexEnvfv: vitaGL only marks the scale uniform dirty through the vector form. */
    if (B.diag == DIAG_USEPROGRAM) {
        const GLfloat scv[4] = { sc, sc, sc, sc };
        glTexEnvfv(GL_TEXTURE_ENV, scale, scv);
    } else {
        glTexEnvf(GL_TEXTURE_ENV, scale, sc);
    }
}

/* Returns the number of active texture stages. */
static int apply_stages(const DrawCmd *d)
{
    int active = 0;
    float tf[4];
    color4(d->tfactor, tf);
    for (int i = 0; i < MAX_STAGES; i++) {
        const DrawStage *st = &d->stage[i];
        glActiveTexture(GL_TEXTURE0 + (GLenum)i);
        glClientActiveTexture(GL_TEXTURE0 + (GLenum)i);
        /* A stage without a texture passes the previous result through, as in D3D
         * (the front end leaves tex 0 for every stage that is off). */
        if (!st->tex) {
            glDisable(GL_TEXTURE_2D);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            continue;
        }
        active++;
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, rq_tex_name(st->tex));
        /* Sampler state lives in the texture object: only changes are sent. */
        if (st->sampler) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, st->minf);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, st->magf);
#if !defined(__vita__)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, st->max_level);
#endif
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, st->wrap_s);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, st->wrap_t);
        }
        /* The combiner setup is a dozen texenv calls: skipped while this unit's
         * inputs are the ones it was last sent with. */
        if (!stage_env[i].valid || stage_env[i].colorop != st->colorop || stage_env[i].colorarg1 != st->colorarg1 ||
            stage_env[i].colorarg2 != st->colorarg2 || stage_env[i].alphaop != st->alphaop ||
            stage_env[i].alphaarg1 != st->alphaarg1 || stage_env[i].alphaarg2 != st->alphaarg2 ||
            stage_env[i].factor != d->tfactor) {
            in_stage_env = 1;
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
            glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, tf);
            setup_combiner(0, st->colorop, st->colorarg1, st->colorarg2);
            setup_combiner(1, st->alphaop == 1u ? 3u : st->alphaop, st->alphaarg1,
                           st->alphaop == 1u ? 1u : st->alphaarg2);
            in_stage_env = 0;
            stage_env[i].valid = 1;
            stage_env[i].colorop = st->colorop;
            stage_env[i].colorarg1 = st->colorarg1;
            stage_env[i].colorarg2 = st->colorarg2;
            stage_env[i].alphaop = st->alphaop;
            stage_env[i].alphaarg1 = st->alphaarg1;
            stage_env[i].alphaarg2 = st->alphaarg2;
            stage_env[i].factor = d->tfactor;
        }
    }
    glActiveTexture(GL_TEXTURE0);
    glClientActiveTexture(GL_TEXTURE0);
    return active;
}

void bk_sampler(const void *draw_stage)
{
    const DrawStage *st = draw_stage;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, rq_tex_name(st->tex));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, st->minf);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, st->magf);
#if !defined(__vita__)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, st->max_level);
#endif
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, st->wrap_s);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, st->wrap_t);
}

/* Lighting inputs: the latest from the front end, and what was last sent to GL.
 * vitaGL re-uploads its uniforms (and transforms light positions) on every
 * glLight/glMaterial call, so the whole setup is skipped while they match. */
static LightSnapshot light_in, light_snap;
static int light_in_new, light_snap_valid;

void bk_lights(const void *p)
{
    light_in = *(const LightSnapshot *)p;
    light_in_new = 1;
}

static void apply_lights(void)
{
    if (!light_in_new)
        return;
    light_in_new = 0;
    const LightSnapshot *cur = &light_in;
    if (light_snap_valid && !memcmp(cur, &light_snap, sizeof(*cur)))
        return;
    light_snap = *cur;
    light_snap_valid = 1;

    float amb[4];
    color4(cur->ambient, amb);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
    glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, cur->mat);
    glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, cur->mat + 4);
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, cur->mat + 8);
    glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, cur->mat + 12);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, cur->mat[16] > 128.0f ? 128.0f : cur->mat[16]);
    if (cur->color_material)
        glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    if (cur->normalize)
        glEnable(GL_NORMALIZE);
    else
        glDisable(GL_NORMALIZE);
    /* Light positions are transformed by the modelview matrix current at glLight time. */
    c_load_matrix(GL_MODELVIEW, cur->view);
#if defined(__vita__)
    /* Lighting with no light still gives emissive + ambient * material in D3D and GL;
     * vitaGL then skips lighting altogether (the vertex color shows instead, often
     * white). A black directional light keeps its lighting path on. */
    int any = 0;
    for (int i = 0; i < MAX_LIGHTS; i++)
        any |= cur->lights[i].enabled;
    static const Light black_light = { .type = 3u, .dir = { 0.0f, 0.0f, 1.0f }, .enabled = 1 };
#endif
    for (int i = 0; i < MAX_LIGHTS; i++) {
        const Light *l = &cur->lights[i];
        GLenum gl = GL_LIGHT0 + (GLenum)i;
#if defined(__vita__)
        if (!any && i == 0)
            l = &black_light;
#endif
        if (!l->enabled) {
            glDisable(gl);
            continue;
        }
        glEnable(gl);
        glLightfv(gl, GL_DIFFUSE, l->diffuse);
        glLightfv(gl, GL_SPECULAR, l->specular);
        glLightfv(gl, GL_AMBIENT, l->ambient);
        float p[4];
        if (l->type == 3u) {
            p[0] = -l->dir[0];
            p[1] = -l->dir[1];
            p[2] = -l->dir[2];
            p[3] = 0.0f;
        } else {
            p[0] = l->pos[0];
            p[1] = l->pos[1];
            p[2] = l->pos[2];
            p[3] = 1.0f;
        }
        glLightfv(gl, GL_POSITION, p);
#if defined(__vita__)
        /* vitaGL takes attenuation only through glLightfv; it has no spot lights. */
        /* Directional lights (and degenerate all-zero factors) get no attenuation;
         * the slot may still hold a previous point light's factors. */
        int unatt = l->type == 3u || (l->att0 == 0.0f && l->att1 == 0.0f && l->att2 == 0.0f);
        GLfloat a0[4] = { unatt ? 1.0f : l->att0, 0, 0, 0 };
        GLfloat a1[4] = { unatt ? 0.0f : l->att1, 0, 0, 0 };
        GLfloat a2[4] = { unatt ? 0.0f : l->att2, 0, 0, 0 };
        glLightfv(gl, GL_CONSTANT_ATTENUATION, a0);
        glLightfv(gl, GL_LINEAR_ATTENUATION, a1);
        glLightfv(gl, GL_QUADRATIC_ATTENUATION, a2);
#else
        glLightf(gl, GL_CONSTANT_ATTENUATION, l->att0);
        glLightf(gl, GL_LINEAR_ATTENUATION, l->att1);
        glLightf(gl, GL_QUADRATIC_ATTENUATION, l->att2);
        if (l->type == 2u) {
            glLightfv(gl, GL_SPOT_DIRECTION, l->dir);
            glLightf(gl, GL_SPOT_CUTOFF, l->phi * 0.5f * 57.29578f);
            glLightf(gl, GL_SPOT_EXPONENT, l->falloff);
        } else {
            glLightf(gl, GL_SPOT_CUTOFF, 180.0f);
        }
#endif
    }
}

static void apply_states_now(const DrawCmd *d);

/* Consecutive draws mostly differ in texture or transforms only: the render
 * states are applied again only when an input differs from the last run or a
 * cached setting changed since (rs_changes). */
static void apply_states(const DrawCmd *d)
{
    /* Two key buffers used in turn: the new key is written where the one before
     * the last was (a copy of the key would be a SceLibc memcpy call). */
    enum { N = 26 };
    static uint32_t keys[2][N], changes_after;
    static int last, valid;
    uint32_t *k = keys[last ^ 1];
    const uint32_t *o = keys[last];
    k[0] = d->zenable;
    k[1] = d->fillmode;
    k[2] = d->shademode;
    k[3] = d->zwrite;
    k[4] = d->alphatest;
    k[5] = d->srcblend;
    k[6] = d->destblend;
    k[7] = d->cullmode;
    k[8] = d->zfunc;
    k[9] = d->alpharef;
    k[10] = d->alphafunc;
    k[11] = d->blend;
    k[12] = d->fog;
    k[13] = d->fogcolor;
    k[14] = d->fogtablemode;
    k[15] = d->fogstart;
    k[16] = d->fogend;
    k[17] = d->fogdensity;
    k[18] = d->colorkey;
    k[19] = d->lighting;
    k[20] = d->fogvertexmode;
    k[21] = (uint32_t)d->L.pretransformed;
    k[22] = (uint32_t)d->L.has_normal << 1 | (uint32_t)d->L.has_color;
    k[23] = (uint32_t)d->L.use_fog;
    k[24] = (uint32_t)B.diag;
    k[25] = (uint32_t)B.cull_override;
    const int lit = !d->L.pretransformed && d->lighting && d->L.has_normal;
    uint32_t diff = !valid || changes_after != rs_changes || (lit && light_in_new);
    for (int i = 0; i < N; i++)
        diff |= k[i] ^ o[i];
    if (!diff)
        return;
    apply_states_now(d);
    last ^= 1;
    changes_after = rs_changes;
    valid = 1;
}

static void apply_states_now(const DrawCmd *d)
{
    const int pretransformed = d->L.pretransformed;
    if (B.diag == DIAG_DEPTH_LEQUAL && !pretransformed) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
    } else if (d->zenable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(gl_cmp(d->zfunc));
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(d->zwrite ? GL_TRUE : GL_FALSE);
    if (d->blend) {
        glEnable(GL_BLEND);
        uint32_t sb = d->srcblend, db = d->destblend;
        if (sb == 12u) {          /* BOTHSRCALPHA */
            sb = 5;
            db = 6;
        } else if (sb == 13u) {   /* BOTHINVSRCALPHA */
            sb = 6;
            db = 5;
        }
        glBlendFunc(gl_blend(sb), gl_blend(db));
    } else {
        glDisable(GL_BLEND);
    }
    if (d->alphatest) {
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(gl_cmp(d->alphafunc), (d->alpharef & 0xFFu) / 255.0f);
    } else if (d->colorkey) {
        /* Color-keyed texels were uploaded with alpha 0. */
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(GL_GREATER, 0.0f);
    } else {
        glDisable(GL_ALPHA_TEST);
    }
    if (d->cullmode == 1u || pretransformed || B.cull_override == 1 || B.diag == DIAG_NO_CULL) {
        glDisable(GL_CULL_FACE);
    } else {
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace((d->cullmode == 3u) != (B.cull_override == 2) ? GL_CW : GL_CCW);
    }
    glShadeModel(d->shademode == 1u ? GL_FLAT : GL_SMOOTH);
    glPolygonMode(GL_FRONT_AND_BACK, d->fillmode == 2u ? GL_LINE : d->fillmode == 1u ? GL_POINT : GL_FILL);

    if (d->fog) {
        glEnable(GL_FOG);
        float fc[4];
        color4(d->fogcolor, fc);
        glFogfv(GL_FOG_COLOR, fc);
        uint32_t mode = d->fogtablemode ? d->fogtablemode : d->fogvertexmode;
        float start, end, dens;
        memcpy(&start, &d->fogstart, 4);
        memcpy(&end, &d->fogend, 4);
        memcpy(&dens, &d->fogdensity, 4);
        if (pretransformed || !mode) {
#if defined(__vita__) && !defined(GL_FOG_COORDINATE_SOURCE)
            /* The SDK's vitaGL has no fog coordinates: game-computed vertex fog is not drawn. */
            glDisable(GL_FOG);
#else
            /* Vertex fog computed by the game: the factor is in the specular alpha
             * (no factor in the vertices: no fog, like a factor of 1). */
            if (d->L.use_fog) {
                glFogi(GL_FOG_COORDINATE_SOURCE, GL_FOG_COORDINATE);
#if !defined(__vita__)
                glFogi(GL_FOG_MODE, GL_LINEAR);
                glFogf(GL_FOG_START, 1.0f);
                glFogf(GL_FOG_END, 0.0f);
#endif
                /* The private vitaGL uses the coordinate as the fog factor whatever
                 * the mode and range (tools/vitagl), which then stay as they are. */
            } else {
#if defined(__vita__)
                glDisable(GL_FOG);
#else
                glFogi(GL_FOG_COORDINATE_SOURCE, GL_FOG_COORDINATE);
                glFogi(GL_FOG_MODE, GL_LINEAR);
                glFogf(GL_FOG_START, 1.0f);
                glFogf(GL_FOG_END, 0.0f);
#endif
            }
#endif
        } else {
#if defined(GL_FOG_COORDINATE_SOURCE)
            glFogi(GL_FOG_COORDINATE_SOURCE, GL_FRAGMENT_DEPTH);
#endif
            glFogi(GL_FOG_MODE, mode == 1u ? GL_EXP : mode == 2u ? GL_EXP2 : GL_LINEAR);
            glFogf(GL_FOG_START, start);
            glFogf(GL_FOG_END, end);
            glFogf(GL_FOG_DENSITY, dens);
        }
    } else {
        glDisable(GL_FOG);
    }

    if (!pretransformed && d->lighting && d->L.has_normal) {
        glEnable(GL_LIGHTING);
        apply_lights();
        /* D3D takes the material color from the vertex only when the vertex has
         * one; otherwise the material's own colors apply. (vitaGL's color
         * material without a color array came out black.) */
        static int color_material = -1;
        int want = light_snap.color_material && d->L.has_color;
        if (want != color_material) {
            color_material = want;
            if (want)
                glEnable(GL_COLOR_MATERIAL);
            else
                glDisable(GL_COLOR_MATERIAL);
        }
    } else {
        glDisable(GL_LIGHTING);
    }
}

/* PR #9: the first-person viewmodel (weapon + arms) is a camera-attached
 * 3D draw. Widening its horizontal FOV like the world (PR #4) makes it
 * render too large/wide, distorting the Glock's texture and pushing the
 * shoulder into view. So the viewmodel keeps the game's native
 * projection (the FOV widening in apply_transforms is gated on NOT being
 * a viewmodel); the world keeps the widened 16:9 FOV. The modelview is a
 * row-major D3D matrix: wv[12..14] is the mesh origin in view space
 * (x right, y up, z forward, camera looks down +z).
 *
 * Detection: a viewmodel draw is a 3D mesh (not pre-transformed) drawn in
 * gameplay whose geometry sits very close to the camera, low and centred.
 * Two tests: (a) the modelview origin (works when the mesh has a proper
 * world matrix positioning it by the camera); (b) a vertex sample (works
 * when the mesh is skinned into world space and drawn with an identity
 * world matrix -- then the origin test sees the camera position, not the
 * mesh). The vertex test samples 5 vertices spread over the mesh and
 * requires ALL of them close to the camera, and the mesh small, so a
 * wall/floor the player stands against (large, or only partly close)
 * does not count. */
static int draw_is_viewmodel(const DrawCmd *d, const float *wv)
{
    if (B.menu_cover)
        return 0;   /* gameplay only: the viewmodel exists only in-game */
    float tx = wv[12], ty = wv[13], tz = wv[14];
    /* PR #10 (Issue 3b): origin diagnostic. Log the modelview origin (plus
     * nv, VBO and texture) of the first 150 non-pretransformed gameplay
     * draws, once per launch, so the viewmodel's real origin cluster can
     * be read from logcat and the bounds below refined from data instead
     * of guessed. The viewmodel is drawn every frame in gameplay, so it
     * is in this burst. Grep logcat for "vm-origin". */
    static int vm_origin_logged;
    if (vm_origin_logged < 150) {
        vm_origin_logged++;
        rt_log("igi: vm-origin nv=%u vbo=%u tex=%u origin=(%.3f, %.3f, %.3f)\n",
               d->nv, d->A.vbo, d->stage[0].tex, tx, ty, tz);
    }
    /* (a) modelview origin: close in front, low, roughly centred. World
     * geometry is excluded: a guard's origin is at its feet/centre,
     * ~1.6 units below the camera (ty <= -0.8); walls/floors have their
     * origin far from the camera. */
    if (tz >= 0.05f && tz <= 1.0f && ty >= -0.6f && ty <= 0.05f &&
        tx >= -0.5f && tx <= 0.5f)
        return 1;
    /* PR #11 (Issue 3): test (c) (VBO-only, wider origin box) is RETIRED
     * -- it never fires. Ray's log proves every gameplay draw has
     * vbo == 0 (the ~150-line vm-origin burst), so a VBO-only test is
     * dead code; the PR #10 premise that the viewmodel is a VBO draw
     * from the shared dynamic vertex buffer is contradicted by the log.
     * Removed rather than kept harmless, so no future reader trusts it. */
    /* (b) vertex sample, small meshes only. (nv == 0 would underflow the
     * (nv - 1) index math below, so it returns here.) PR #10: the cap is
     * the engine's 4000, not 1500 -- a weapon + arms skinned mesh can
     * exceed 1500 vertices; the sample cost is bounded (5 vertices).
     * PR #11: the 5 sampled vertices are computed once and used for BOTH
     * the tight-box test (b) and the looser-box candidate probe below,
     * so the probe costs no extra sampling. Do NOT widen (b)'s box here
     * -- the looser-box dump identifies the viewmodel's texture(s) first,
     * and the next round gates on texture. */
    if (d->nv == 0 || d->nv > 4000 || !d->A.pos || d->L.pos_size != 3 || d->A.vbo != 0)
        return 0;
    int stride = d->A.stride > 0 ? d->A.stride : (int)(3 * sizeof(float));
    const char *base = (const char *)d->A.pos;
    static const uint32_t frac[5] = { 0, 1, 2, 3, 4 };   /* 0, 1/4, 1/2, 3/4, end */
    float sv[5][3];
    for (int k = 0; k < 5; k++) {
        uint32_t i = (uint32_t)((uint64_t)(d->nv - 1) * frac[k] / 4);
        const float *p = (const float *)(base + (size_t)i * (size_t)stride);
        /* Row-vector transform by the modelview: v' = v * wv. */
        sv[k][0] = p[0] * wv[0] + p[1] * wv[4] + p[2] * wv[8] + wv[12];
        sv[k][1] = p[0] * wv[1] + p[1] * wv[5] + p[2] * wv[9] + wv[13];
        sv[k][2] = p[0] * wv[2] + p[1] * wv[6] + p[2] * wv[10] + wv[14];
    }
    int tight = 1, loose = 1;
    for (int k = 0; k < 5; k++) {
        float vx = sv[k][0], vy = sv[k][1], vz = sv[k][2];
        if (vz < -0.3f || vz > 1.5f || vy < -0.9f || vy > 0.3f ||
            vx < -0.8f || vx > 0.8f)
            tight = 0;
        if (vz < -0.5f || vz > 2.5f || vy < -1.2f || vy > 0.6f ||
            vx < -1.2f || vx > 1.2f)
            loose = 0;
    }
    /* PR #11 (Issue 3): vm-candidate probe -- a draw whose sampled
     * vertices all fall in the LOOSER near-camera box is a viewmodel
     * candidate (the real weapon + arms mesh is larger than test (b)'s
     * tight box, so (b) misses it). Log each DISTINCT texture once per
     * launch (up to 32), so the next logcat shows the viewmodel's
     * texture id(s) -- the ones present in every frame while the weapon
     * is visible -- and the next round gates the widening on texture
     * instead of on vertex positions. Grep logcat for "vm-candidate". */
    if (loose) {
        static uint32_t vm_cand_tex[32];
        static int vm_cand_n;
        uint32_t tex = d->stage[0].tex;
        int seen = 0;
        for (int i = 0; i < vm_cand_n; i++)
            if (vm_cand_tex[i] == tex) {
                seen = 1;
                break;
            }
        if (!seen && vm_cand_n < 32) {
            vm_cand_tex[vm_cand_n++] = tex;
            rt_log("igi: vm-candidate tex=%u nv=%u\n", tex, d->nv);
        }
    }
    return tight;
}

static void apply_transforms(const DrawCmd *d)
{
    if (d->L.pretransformed) {
        /* World geometry first: a perspective-projected draw is never a menu
         * backdrop, even when it spans the whole render target (large terrain
         * meshes and ground planes do). Only a non-world draw that covers the
         * target is a backdrop. The old order (full first) let a full-screen
         * terrain draw take the cover crop (top/bottom cut) while neighbouring
         * world draws did not, tearing the world apart vertically. */
        int perspective_projected = draw_is_perspective_projected(d);
        int full = !perspective_projected && draw_is_full_target(d);
        /* PR #10 (Issue 1): gameplay HUD draws are re-anchored to the
         * screen edges (full-width centre mapping, uniform scale -- see
         * load_hud_ortho) instead of the centred 4:3 rect. Menu draws
         * and full-target backdrops keep the centred rect. VBO draws
         * cannot be read here, so they keep the centred rect (unchanged)
         * -- if the HUD is still inset on device, its draws are VBO and
         * the centre must come from another source. */
        if (!B.menu_cover && !perspective_projected && !full) {
            float cx = draw_centre_x(d);
            if (cx >= 0.0f) {
                load_hud_ortho(cx, d->stage[0].tex && d->stage[0].magf == GL_NEAREST);
                return;
            }
        }
        load_screen_ortho_mode(d->stage[0].tex && d->stage[0].magf == GL_NEAREST, full,
                               perspective_projected);
        return;
    }
    GLint x, y;
    GLsizei w, h;
    if (B.menu_cover && B.fb_w > 0 && B.fb_h > 0 && B.rt_w > 0 && B.rt_h > 0) {
        int32_t x0 = (int32_t)((int64_t)d->vp_x * B.fb_w / B.rt_w);
        int32_t x1 = (int32_t)((int64_t)(d->vp_x + d->vp_w) * B.fb_w / B.rt_w);
        int32_t y0 = (int32_t)((int64_t)d->vp_y * B.fb_h / B.rt_h);
        int32_t y1 = (int32_t)((int64_t)(d->vp_y + d->vp_h) * B.fb_h / B.rt_h);
        x = x0;
        y = B.fb_h - y1;
        w = x1 - x0;
        h = y1 - y0;
    } else {
        to_fb(d->vp_x, d->vp_y, d->vp_w, d->vp_h, &x, &y, &w, &h);
    }
    c_viewport(x, y, w, h);
    /* Consecutive draws often differ in texture only: the product is kept with its factors.
     * (Computed here, before the projection: the viewmodel test below needs
     * the modelview before the FOV widening.) */
    static float last_w[16], last_v[16], wv[16];
    static int wv_valid;
    if (!wv_valid || !mat_equal(last_w, d->world) || !mat_equal(last_v, d->view)) {
        mat_copy(last_w, d->world);
        mat_copy(last_v, d->view);
        mat_mul(d->world, d->view, wv);
        wv_valid = 1;
    }
    /* PR #9: the first-person viewmodel keeps the game's native projection
     * (no FOV widening). Widening a camera-attached weapon like the world
     * makes it render too large/wide, distorting the Glock's texture and
     * pushing the shoulder into view. (PR #8's viewmodel position offset
     * is removed -- it patched the position for what was actually an FOV
     * cause.) */
    int is_viewmodel = draw_is_viewmodel(d, wv);
    /* PR #11 (Issue 3): log the FIRST 32 gated draws per launch (not just
     * the first one), so the next logcat shows how many distinct draws
     * are gated per frame and their textures. The PR #10 once-only log
     * proved the gate fires but hid that it fires once in ~57 s -- the
     * regular viewmodel matches no test. If only one small draw per
     * frame is gated while the weapon is visibly wrong, the viewmodel
     * is multi-draw and only one part matches. Grep logcat for
     * "viewmodel draw kept at native FOV". */
    if (is_viewmodel) {
        static int vm_logged;
        if (vm_logged < 32) {
            vm_logged++;
            rt_log("igi: viewmodel draw kept at native FOV (nv=%u pos_size=%d vbo=%u tex=%u origin=(%.3f, %.3f, %.3f))\n",
                   d->nv, d->L.pos_size, d->A.vbo, d->stage[0].tex, wv[12], wv[13], wv[14]);
        }
    }
    /* D3D clip-space z is [0, w]; GL wants [-w, w]: z' = 2z - w. */
    float p[16];
    mat_copy(p, d->proj);
    /* True widescreen: when the game image is wider than the 4:3 render
     * target, widen the horizontal field of view so the image is not
     * stretched. A D3D perspective projection has xScale =
     * 1/(aspect*tan(vfov/2)) in M[0][0]; scaling it by (render-target
     * aspect)/(viewport aspect) keeps the vertical FOV and widens the
     * horizontal FOV to match the viewport, so circles stay round and
     * people do not look fat. Only perspective projections are widened
     * (M[2][3]==1, M[3][3]==0); orthographic projections (menus, HUD)
     * are left alone. With a 4:3 viewport (aspect=keep pillarbox) the
     * factor is 1, so nothing changes there. The viewmodel is NOT widened
     * (see above) -- it keeps the game's native FOV. */
    if (B.vp_w > 0 && B.vp_h > 0 && B.rt_w > 0 && B.rt_h > 0) {
        float rt_aspect = (float)B.rt_w / (float)B.rt_h;
        float vp_aspect = B.menu_cover ? (float)B.fb_w / (float)B.fb_h : (float)B.vp_w / (float)B.vp_h;
        if (!is_viewmodel && vp_aspect > rt_aspect && fabsf(d->proj[11] - 1.0f) < 0.001f &&
            fabsf(d->proj[15]) < 0.001f && d->proj[0] != 0.0f)
            p[0] = d->proj[0] * (rt_aspect / vp_aspect);
    }
    int remap = use_z_remap();
    if (remap)
        c_depthrange(d->vp_minz, d->vp_maxz);
    else
        d3d_depth_range(d->vp_minz, d->vp_maxz);
    if (remap)
        for (int r = 0; r < 4; r++)
            p[r * 4 + 2] = 2.0f * d->proj[r * 4 + 2] - d->proj[r * 4 + 3];
    c_load_matrix(GL_PROJECTION, p);
    /* The modelview is always the pristine wv (no viewmodel offset). */
    c_load_matrix(GL_MODELVIEW, wv);
}

static GLenum gl_prim(int prim)
{
    switch (prim) {
    case PRIM_POINTS: return GL_POINTS;
    case PRIM_LINES: return GL_LINES;
    case PRIM_LINE_STRIP: return GL_LINE_STRIP;
    case PRIM_TRIANGLE_STRIP: return GL_TRIANGLE_STRIP;
    case PRIM_TRIANGLE_FAN: return GL_TRIANGLE_FAN;
    default: return GL_TRIANGLES;
    }
}

/* Client array pointers: re-sent only when they change (GL reads them at draw
 * time). The key includes the buffer object the pointer is an offset into. */
enum { PTR_VERTEX, PTR_COLOR, PTR_NORMAL, PTR_FOG, PTR_TEX0, PTR_COUNT = PTR_TEX0 + MAX_STAGES };
static struct {
    const void *p;
    GLuint vbo;
    int size, stride;
} ptr_cache[PTR_COUNT];

/* Forgets every cached pointer (after pointer calls made elsewhere). */
static void ptr_cache_reset(void)
{
    for (int i = 0; i < PTR_COUNT; i++)
        ptr_cache[i].size = -1;
}

/* Forget every cached piece of GL state. Any code that issues raw GL calls
 * outside this file (the Android startup splash/video) bypasses these caches
 * and leaves them stale: a later backend draw then skips re-applying state
 * it believes is already set, while the real GL state is different. That
 * made the startup Skip button draw with GL_TEXTURE_2D still enabled (so its
 * quads sampled the video texture and came out black) and left the game's
 * first frames with wrong state (black menu). This only resets the caches;
 * the next draw re-applies the real GL state through the normal wrappers. */
void bk_invalidate_state(void)
{
    for (int i = 0; i < CACHE_SLOTS; i++)
        cache[i].valid = 0;
    cur_unit = cur_client_unit = GL_TEXTURE0;
    memset(enable_slots, 0, sizeof(enable_slots));
    memset(client_slots, 0, sizeof(client_slots));
    mcache.vp_valid = mcache.dr_valid = mcache.proj_valid = mcache.mv_valid = mcache.mode_valid = 0;
    color_cache_valid = 0;
    in_stage_env = 0;
    ptr_cache_reset();
}

static int ptr_changed(int slot, GLuint vbo, const void *p, int size, int stride)
{
    if (ptr_cache[slot].p == p && ptr_cache[slot].vbo == vbo && ptr_cache[slot].size == size &&
        ptr_cache[slot].stride == stride)
        return 0;
    ptr_cache[slot].p = p;
    ptr_cache[slot].vbo = vbo;
    ptr_cache[slot].size = size;
    ptr_cache[slot].stride = stride;
    return 1;
}

void bk_draw(const void *cmd)
{
    const DrawCmd *d = cmd;
    const Layout *L = &d->L;
    const DrawArrays *A = &d->A;
    const uint32_t nv = d->nv, ni = d->ni;
    /* PR #10 (Issue 2): suppress the game's menu cursor sprite. The cursor
     * position is still tracked for hit-testing and the D-pad highlight;
     * only its rendering is hidden. See draw_is_cursor_sprite(). */
    if (draw_is_cursor_sprite(d))
        return;
    uint64_t t0 = bk_now();
#if defined(__vita__)
    /* The arena buffer objects point at this draw's data (no copy in vitaGL). */
    if (A->vbo_data) {
        glBindBuffer(GL_ARRAY_BUFFER, rq_buf_name(A->vbo));
        vglBufferData(GL_ARRAY_BUFFER, A->vbo_data);
    }
    if (A->ibo_data) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, rq_buf_name(A->ibo));
        vglBufferData(GL_ELEMENT_ARRAY_BUFFER, A->ibo_data);
    }
#endif
    apply_states(d);
    int stages = apply_stages(d);
    apply_transforms(d);

    /* Pointers are offsets into A->vbo while it is bound (vitaGL and GL record
     * the binding with each pointer). */
    const GLuint vbo = A->vbo;
    const int st = A->stride;
    if (vbo)
        glBindBuffer(GL_ARRAY_BUFFER, rq_buf_name(vbo));
    glEnableClientState(GL_VERTEX_ARRAY);
    if (ptr_changed(PTR_VERTEX, vbo, A->pos, L->pos_size, st))
        glVertexPointer(L->pos_size, GL_FLOAT, st, A->pos);
    if (L->use_color) {
        glEnableClientState(GL_COLOR_ARRAY);
        if (ptr_changed(PTR_COLOR, vbo, A->col, 4, st))
            glColorPointer(4, GL_UNSIGNED_BYTE, st, A->col);
    } else {
        glDisableClientState(GL_COLOR_ARRAY);
        glColor4f(1, 1, 1, 1);
    }
    if (L->has_normal) {
        glEnableClientState(GL_NORMAL_ARRAY);
        if (ptr_changed(PTR_NORMAL, vbo, A->nrm, 3, st))
            glNormalPointer(GL_FLOAT, st, A->nrm);
    } else {
        glDisableClientState(GL_NORMAL_ARRAY);
    }
#if !defined(__vita__)
    if (L->use_fog) {
        glEnableClientState(GL_FOG_COORDINATE_ARRAY);
        if (ptr_changed(PTR_FOG, vbo, A->fog, 1, st))
            glFogCoordPointer(GL_FLOAT, st, A->fog);
    } else {
        glDisableClientState(GL_FOG_COORDINATE_ARRAY);
        glFogCoordf(1.0f);
    }
#endif
    for (int s = 0; s < stages; s++) {
        glClientActiveTexture(GL_TEXTURE0 + (GLenum)s);
        if (s < L->stages && L->uv_src[s] >= 0) {
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
#if defined(__vita__)
            /* The fog coordinate rides along as uv0's third component (layout_init). */
            const int uv_size = s == 0 && L->use_fog ? 3 : 2;
#else
            const int uv_size = 2;
#endif
            if (ptr_changed(PTR_TEX0 + s, vbo, A->uv[s], uv_size, st))
                glTexCoordPointer(uv_size, GL_FLOAT, st, A->uv[s]);
        } else {
#if defined(__vita__)
            /* Audit experiment (diagnostic mode 9): zero texcoord array on units
             * without texture coordinates. Off by default. */
            if (B.diag != DIAG_ZERO_UV) {
                glDisableClientState(GL_TEXTURE_COORD_ARRAY);
                ptr_cache[PTR_TEX0 + s].size = -1;
            } else {
                static float *zero_uv;
                static uint32_t zero_uv_cap;
                if (nv > zero_uv_cap) {
                    zero_uv_cap = nv + 1024u;
                    free(zero_uv);
                    zero_uv = calloc(zero_uv_cap, 8u);
                }
                if (vbo)
                    glBindBuffer(GL_ARRAY_BUFFER, 0);
                glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                glTexCoordPointer(2, GL_FLOAT, 0, zero_uv);
                ptr_cache[PTR_TEX0 + s].size = -1;
                if (vbo)
                    glBindBuffer(GL_ARRAY_BUFFER, rq_buf_name(vbo));
            }
#else
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glMultiTexCoord2f(GL_TEXTURE0 + (GLenum)s, 0, 0);
#endif
        }
    }
    glClientActiveTexture(GL_TEXTURE0);
    if (vbo)
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    uint64_t t1 = bk_now();
    t_state_us += t1 - t0;

    if (!rq_on)
        PROF_HOST(PROF_H_GLDRAW);
    /* The index range is known: glDrawRangeElements spares vitaGL a scan of the
     * indices for the highest one before copying the vertex arrays. */
    if (A->ibo) {
        if (!A->ibo_data)
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, rq_buf_name(A->ibo));
        glDrawRangeElements(gl_prim(d->prim), 0, nv - 1u, (GLsizei)ni, GL_UNSIGNED_SHORT, (const void *)0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    } else if (d->idx) {
        glDrawRangeElements(gl_prim(d->prim), 0, nv - 1u, (GLsizei)ni, GL_UNSIGNED_SHORT, d->idx);
    } else {
        glDrawArrays(gl_prim(d->prim), 0, (GLsizei)nv);
    }
    if (L->use_color)
        color_cache_valid = 0;   /* GL leaves the current color undefined after a color array */
    t_gl_us += bk_now() - t1;
}

/* ---- on-screen performance overlay ---------------------------------------- */

/* 3x5 pixel glyphs, one bit per pixel (4 = left column), rows top to bottom. */
static const uint16_t *glyph(char ch)
{
    static const uint16_t digits[10][5] = {
        { 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 }, { 7, 1, 7, 1, 7 }, { 5, 5, 7, 1, 1 },
        { 7, 4, 7, 1, 7 }, { 7, 4, 7, 5, 7 }, { 7, 1, 1, 1, 1 }, { 7, 5, 7, 5, 7 }, { 7, 5, 7, 1, 7 },
    };
    static const uint16_t letters[26][5] = {
        { 2, 5, 7, 5, 5 }, { 6, 5, 6, 5, 6 }, { 3, 4, 4, 4, 3 }, { 6, 5, 5, 5, 6 }, { 7, 4, 6, 4, 7 },   /* A-E */
        { 7, 4, 6, 4, 4 }, { 7, 4, 5, 5, 7 }, { 5, 5, 7, 5, 5 }, { 7, 2, 2, 2, 7 }, { 1, 1, 1, 5, 2 },   /* F-J */
        { 5, 5, 6, 5, 5 }, { 4, 4, 4, 4, 7 }, { 5, 7, 7, 5, 5 }, { 5, 7, 7, 7, 5 }, { 2, 5, 5, 5, 2 },   /* K-O */
        { 6, 5, 6, 4, 4 }, { 2, 5, 5, 6, 3 }, { 6, 5, 6, 5, 5 }, { 7, 4, 7, 1, 7 }, { 7, 2, 2, 2, 2 },   /* P-T */
        { 5, 5, 5, 5, 7 }, { 5, 5, 5, 5, 2 }, { 5, 5, 7, 7, 5 }, { 5, 5, 2, 5, 5 }, { 5, 5, 2, 2, 2 },   /* U-Y */
        { 7, 1, 2, 4, 7 },                                                                             /* Z */
    };
    static const uint16_t dot[5] = { 0, 0, 0, 0, 2 };
    if (ch >= '0' && ch <= '9')
        return digits[ch - '0'];
    if (ch >= 'A' && ch <= 'Z')
        return letters[ch - 'A'];
    if (ch >= 'a' && ch <= 'z')
        return letters[ch - 'a'];
    if (ch == '.')
        return dot;
    return NULL;
}

/* Overlay quads as a vertex array (immediate mode is a call per vertex in vitaGL),
 * rebuilt only when the text changes. Each quad is two triangles: GL_TRIANGLES is
 * a native sceGxm primitive, unlike the emulated GL_QUADS (see bk_buttons). */
#define OVERLAY_MAX_VERTS 49152
static float ov_verts[OVERLAY_MAX_VERTS * 2];
static int ov_count;

static void ov_quad(float x0, float y0, float x1, float y1)
{
    if (ov_count + 6 > OVERLAY_MAX_VERTS)
        return;
    float *v = &ov_verts[ov_count * 2];
    v[0] = x0; v[1] = y0; v[2] = x1; v[3] = y0; v[4] = x1; v[5] = y1;   /* tri 1 */
    v[6] = x0; v[7] = y0; v[8] = x1; v[9] = y1; v[10] = x0; v[11] = y1; /* tri 2 */
    ov_count += 6;
}

static void overlay_text(float x, float y, float px, const char *s)
{
    for (; *s; s++, x += 4.0f * px) {
        const uint16_t *g = glyph(*s);
        if (!g)
            continue;
        for (int row = 0; row < 5; row++)
            for (int col = 0; col < 3; col++)
                if (g[row] & (4u >> col)) {
                    float x0 = x + (float)col * px, y0 = y + (float)row * px;
                    ov_quad(x0, y0, x0 + px, y0 + px);
                }
    }
}

void bk_overlay(const void *p)
{
    const OverlayCmd *o = p;
    size_t width = 0;
    for (int i = 0; i < OVERLAY_LINES; i++) {
        size_t l = strlen(o->lines[i]);
        width = l > width ? l : width;
    }
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glActiveTexture(GL_TEXTURE1);
    glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_TEXTURE_2D);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    c_viewport(0, 0, B.fb_w, B.fb_h);
    float m[16];
    ortho_matrix(0, B.fb_w, B.fb_h, 0, -1, 1, m);
    c_load_matrix(GL_PROJECTION, m);
    c_load_matrix(GL_MODELVIEW, identity_matrix);
    float px = (float)B.fb_h / 181.0f;   /* ~3 px per font pixel at 544 lines */
    float bw = px * (float)(width * 4u + 2u), bh = px * (float)(OVERLAY_LINES * 6 + 1);
    static char prev[OVERLAY_LINES][40];
    static float prev_px;
    if (memcmp(prev, o->lines, sizeof(prev)) || prev_px != px) {
        memcpy(prev, o->lines, sizeof(prev));
        prev_px = px;
        ov_count = 0;
        ov_quad(0, 0, bw, bh);   /* background: first quad */
        for (int i = 0; i < OVERLAY_LINES; i++)
            overlay_text(px, px * (1.0f + 6.0f * (float)i), px, o->lines[i]);
    }
    /* Background (first quad = 6 verts) in black, then the glyphs in yellow, each
     * group from the start of its own vertex pointer (first = 0). */
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, ov_verts);
    ptr_cache_reset();
    glColor4f(0, 0, 0, 1);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glColor4f(1, 1, 0, 1);
    if (ov_count > 6) {
        glVertexPointer(2, GL_FLOAT, 0, &ov_verts[6 * 2]);
        ptr_cache_reset();
        glDrawArrays(GL_TRIANGLES, 0, ov_count - 6);
    }
    glColor4f(1, 1, 1, 1);
}

/* ---- on-screen touch buttons ---------------------------------------------- */

/* The buttons are untextured, blended quads over the HUD (semi-transparent), in
 * three groups each drawn with one glDrawArrays: bodies (filled, dark), a thin
 * border per button, and labels (bright glyphs). A separate vertex buffer keeps
 * the overlay's cached geometry intact.
 *
 * Each rectangle is two triangles (GL_TRIANGLES): unlike GL_QUADS, which vitaGL
 * emulates as a non-native primitive drawn through a shared, zero-based index
 * buffer (the `first` offset only shifts the vertex stream), GL_TRIANGLES maps
 * straight to a native sceGxm draw. On the real Vita the GL_QUADS path closed the
 * game when the buttons were enabled; the native triangle path draws them fine. */
#define BTN_MAX_VERTS 8192   /* Android circles/icons/text need more than the Vita rects */
static float btn_verts[BTN_MAX_VERTS * 2];
static int btn_count;

static void btn_quad(float x0, float y0, float x1, float y1)
{
    if (btn_count + 6 > BTN_MAX_VERTS)
        return;
    float *v = &btn_verts[btn_count * 2];
    v[0] = x0; v[1] = y0; v[2] = x1; v[3] = y0; v[4] = x1; v[5] = y1;   /* tri 1 */
    v[6] = x0; v[7] = y0; v[8] = x1; v[9] = y1; v[10] = x0; v[11] = y1; /* tri 2 */
    btn_count += 6;
}

/* A label glyph centred in the button (px = font-pixel size). */
static void btn_label(char ch, float cx, float cy, float px)
{
    const uint16_t *g = glyph(ch);
    if (!g)
        return;
    float x = cx - 1.5f * px, y = cy - 2.5f * px;   /* 3x5 glyph centred */
    for (int row = 0; row < 5; row++)
        for (int col = 0; col < 3; col++)
            if (g[row] & (4u >> col)) {
                float x0 = x + (float)col * px, y0 = y + (float)row * px;
                btn_quad(x0, y0, x0 + px, y0 + px);
            }
}

/* ---- Android on-screen buttons (style 1) ----------------------------------
 * Ray's 1:1 reference: thin white circle outlines with a line-drawn icon, or
 * plain white text, no filled body, no background, no glow. Everything is
 * built from triangles into btn_verts like the Vita path (gl4es/GLES has no
 * reliable line width), so a "line" is a thin quad and a circle is a ring of
 * quads. Coordinates are drawable pixels, y down. */

static void btn_tri(float ax, float ay, float bx, float by, float cx, float cy)
{
    if (btn_count + 3 > BTN_MAX_VERTS)
        return;
    float *v = &btn_verts[btn_count * 2];
    v[0] = ax; v[1] = ay; v[2] = bx; v[3] = by; v[4] = cx; v[5] = cy;
    btn_count += 3;
}

static void btn_quad4(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3)
{
    btn_tri(x0, y0, x1, y1, x2, y2);
    btn_tri(x0, y0, x2, y2, x3, y3);
}

/* A thick line segment (x0,y0)-(x1,y1), thickness t, as one quad. */
static void btn_line(float x0, float y0, float x1, float y1, float t)
{
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.001f)
        return;
    float nx = -dy / len * t * 0.5f, ny = dx / len * t * 0.5f;
    btn_quad4(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny);
}

/* A circle outline (ring) of radius r and thickness t, as quads. */
static void btn_circle_outline(float cx, float cy, float r, float t)
{
    if (r <= 0.0f || t <= 0.0f)
        return;
    const int N = 28;
    float ri = r - t;
    if (ri < 0.0f)
        ri = 0.0f;
    for (int i = 0; i < N; i++) {
        float a0 = (float)i / (float)N * 6.283185307f, a1 = (float)(i + 1) / (float)N * 6.283185307f;
        float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
        btn_quad4(cx + c0 * r, cy + s0 * r, cx + c1 * r, cy + s1 * r,
                  cx + c1 * ri, cy + s1 * ri, cx + c0 * ri, cy + s0 * ri);
    }
}

/* A filled circle of radius r (triangle fan). */
static void btn_circle_fill(float cx, float cy, float r)
{
    if (r <= 0.0f)
        return;
    const int N = 20;
    for (int i = 0; i < N; i++) {
        float a0 = (float)i / (float)N * 6.283185307f, a1 = (float)(i + 1) / (float)N * 6.283185307f;
        btn_tri(cx, cy, cx + cosf(a0) * r, cy + sinf(a0) * r, cx + cosf(a1) * r, cy + sinf(a1) * r);
    }
}

/* Multi-character text (the 3x5 glyphs, same scale as the overlay); x,y is the
 * top-left of the first glyph, px the font-pixel size. */
static void btn_text(const char *s, float x, float y, float px)
{
    if (!s)
        return;
    for (; *s; s++, x += 4.0f * px) {
        const uint16_t *g = glyph(*s);
        if (!g)
            continue;
        for (int row = 0; row < 5; row++)
            for (int col = 0; col < 3; col++)
                if (g[row] & (4u >> col)) {
                    float x0 = x + (float)col * px, y0 = y + (float)row * px;
                    btn_quad(x0, y0, x0 + px, y0 + px);
                }
    }
}

/* Width of a text string at font-pixel size px (for centring / hit rects). */
static float btn_text_w(const char *s, float px)
{
    if (!s || !*s)
        return 0.0f;
    return (float)strlen(s) * 4.0f * px - px;
}

/* One Android icon, centred at (cx,cy) in a button of diameter s; px is the
 * font-pixel size (line thickness). kx,ky is the joystick knob offset (only
 * AND_ICON_STICK uses it). All icons are thin white line shapes. */
static void btn_icon(uint8_t icon, float cx, float cy, float s, float px, float kx, float ky)
{
    float r = s * 0.5f, t = px * 0.5f;   /* button radius, line thickness (half a glyph pixel, as in the reference) */
    float u = s / 100.0f;         /* icon unit: 1/100 of the button diameter */
    switch (icon) {
    case AND_ICON_BULLET:        /* fire: a diagonal rifle bullet (capsule + pointed tip, up-right) */
        btn_line(cx - 18 * u, cy + 18 * u, cx + 8 * u, cy - 8 * u, 12 * u);
        btn_tri(cx + 12 * u, cy - 4 * u, cx + 4 * u, cy - 12 * u, cx + 24 * u, cy - 24 * u);
        break;
    case AND_ICON_CROSSHAIR:     /* aim: centre dot + four ticks */
        btn_circle_fill(cx, cy, r * 0.10f);
        btn_line(cx - r * 0.78f, cy, cx - r * 0.34f, cy, t);
        btn_line(cx + r * 0.34f, cy, cx + r * 0.78f, cy, t);
        btn_line(cx, cy - r * 0.78f, cx, cy - r * 0.34f, t);
        btn_line(cx, cy + r * 0.34f, cx, cy + r * 0.78f, t);
        break;
    case AND_ICON_RUN:           /* sprint: an upright running figure, mid-stride (PR #10 -- not crouched) */
        btn_circle_fill(cx + 2 * u, cy - 32 * u, 6 * u);                        /* head */
        btn_line(cx + 2 * u, cy - 24 * u, cx, cy + 2 * u, t);                  /* torso, upright */
        btn_line(cx + 2 * u, cy - 18 * u, cx + 20 * u, cy - 2 * u, t);         /* arm front, swinging forward */
        btn_line(cx + 2 * u, cy - 18 * u, cx - 16 * u, cy - 4 * u, t);         /* arm back, swinging back */
        btn_line(cx, cy + 2 * u, cx + 22 * u, cy + 26 * u, t);                 /* leg front, stride forward */
        btn_line(cx, cy + 2 * u, cx - 20 * u, cy + 28 * u, t);                 /* leg back, stride back */
        break;
    case AND_ICON_JUMP:          /* jump: a leaping figure, mid-stride (as in the reference) */
        btn_circle_fill(cx + 10 * u, cy - 34 * u, 6 * u);                       /* head */
        btn_line(cx + 8 * u, cy - 26 * u, cx - 2 * u, cy + 2 * u, t);           /* torso, leaning forward */
        btn_line(cx + 6 * u, cy - 18 * u, cx + 24 * u, cy - 8 * u, t);          /* arm front */
        btn_line(cx + 6 * u, cy - 18 * u, cx - 14 * u, cy - 2 * u, t);          /* arm back */
        btn_line(cx - 2 * u, cy + 2 * u, cx + 18 * u, cy + 26 * u, t);          /* leg front, extended */
        btn_line(cx - 2 * u, cy + 2 * u, cx - 20 * u, cy + 28 * u, t);          /* leg back */
        break;
    case AND_ICON_HAMBURGER:     /* menu: three lines */
        btn_line(cx - 20 * u, cy - 16 * u, cx + 20 * u, cy - 16 * u, t);
        btn_line(cx - 20 * u, cy, cx + 20 * u, cy, t);
        btn_line(cx - 20 * u, cy + 16 * u, cx + 20 * u, cy + 16 * u, t);
        break;
    case AND_ICON_GOGGLES:       /* goggles/binoculars: two lens rings + bridge (PR #8) */
        btn_circle_outline(cx - 15 * u, cy - 4 * u, 13 * u, t);               /* lens L */
        btn_circle_outline(cx + 15 * u, cy - 4 * u, 13 * u, t);               /* lens R */
        btn_line(cx - 2 * u, cy - 10 * u, cx + 2 * u, cy - 10 * u, t);        /* bridge */
        btn_line(cx - 15 * u, cy + 9 * u, cx - 22 * u, cy + 22 * u, t);       /* barrel L */
        btn_line(cx + 15 * u, cy + 9 * u, cx + 22 * u, cy + 22 * u, t);       /* barrel R */
        break;
    case AND_ICON_RELOAD:        /* reload: three slanted bars + a small arrow (as in the reference) */
        btn_line(cx - 16 * u, cy - 18 * u, cx - 12 * u, cy + 18 * u, t * 1.5f);
        btn_line(cx - 2 * u, cy - 18 * u, cx + 2 * u, cy + 18 * u, t * 1.5f);
        btn_line(cx + 12 * u, cy - 18 * u, cx + 16 * u, cy + 18 * u, t * 1.5f);
        btn_line(cx + 14 * u, cy - 24 * u, cx + 24 * u, cy - 30 * u, t);
        btn_line(cx + 24 * u, cy - 30 * u, cx + 24 * u, cy - 20 * u, t);
        break;
    case AND_ICON_USE:           /* use: a door with an arrow leaving to the right (as in the reference) */
        btn_line(cx - 16 * u, cy - 22 * u, cx - 16 * u, cy + 22 * u, t);        /* door, left edge */
        btn_line(cx - 16 * u, cy - 22 * u, cx + 4 * u, cy - 22 * u, t);         /* door, top */
        btn_line(cx - 16 * u, cy + 22 * u, cx + 4 * u, cy + 22 * u, t);         /* door, bottom */
        btn_line(cx - 4 * u, cy, cx + 20 * u, cy, t);                           /* arrow shaft */
        btn_line(cx + 20 * u, cy, cx + 10 * u, cy - 8 * u, t);                  /* arrowhead */
        btn_line(cx + 20 * u, cy, cx + 10 * u, cy + 8 * u, t);
        break;
    case AND_ICON_WEAPON:        /* next weapon: two opposing arrows */
        btn_line(cx - 20 * u, cy - 10 * u, cx + 14 * u, cy - 10 * u, t);
        btn_line(cx + 20 * u, cy - 10 * u, cx + 8 * u, cy - 18 * u, t);
        btn_line(cx + 20 * u, cy - 10 * u, cx + 8 * u, cy - 2 * u, t);
        btn_line(cx + 20 * u, cy + 10 * u, cx - 14 * u, cy + 10 * u, t);
        btn_line(cx - 20 * u, cy + 10 * u, cx - 8 * u, cy + 2 * u, t);
        btn_line(cx - 20 * u, cy + 10 * u, cx - 8 * u, cy + 18 * u, t);
        break;
    case AND_ICON_STICK:         /* joystick: a solid white dot (the knob); no ring in the reference */
        btn_circle_fill(cx + kx, cy + ky, r * 0.95f);
        break;
    default:
        break;
    }
}

void bk_buttons(const void *p)
{
    const ButtonsCmd *c = p;
    if (c->n <= 0)
        return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE1);
    glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_TEXTURE_2D);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    c_viewport(0, 0, B.fb_w, B.fb_h);
    float m[16];
    ortho_matrix(0, B.fb_w, B.fb_h, 0, -1, 1, m);
    c_load_matrix(GL_PROJECTION, m);
    c_load_matrix(GL_MODELVIEW, identity_matrix);
    float px = (float)B.fb_h / 181.0f;   /* same glyph scale as the overlay */
    float bw = px;                        /* border thickness */
    float abw = px * 0.5f;                /* Android outline thickness: the reference's circle
                                           * outlines and icon strokes are about half a glyph
                                           * pixel (~2 px on a 720p screen), not a full one */

    /* All vertices are built once into btn_verts in contiguous groups; each
     * group is then drawn from the start of its own vertex pointer (first = 0).
     * Groups 1-3 are the Vita look (style 0, unchanged); groups 4-5 are the
     * Android look (style 1): thin white circle outlines + line icons, and
     * plain white text -- no filled body, no background, no glow. */
    btn_count = 0;
    /* Group 1: filled bodies (Vita only; Android buttons have no fill). */
    int g1_first = btn_count;
    for (int i = 0; i < c->n; i++) {
        const OnscreenButton *b = &c->b[i];
        if (b->style)
            continue;
        btn_quad(b->x, b->y, b->x + b->w, b->y + b->h);
    }
    int g1_n = btn_count - g1_first;
    /* Groups 2a/2b: a 1-wide frame per button, idle (grey) then pressed (yellow). Vita only. */
    int g2_first[2], g2_n[2];
    for (int pass = 0; pass < 2; pass++) {
        g2_first[pass] = btn_count;
        for (int i = 0; i < c->n; i++) {
            const OnscreenButton *b = &c->b[i];
            if (b->style || (int)b->pressed != pass)
                continue;
            float x0 = b->x, y0 = b->y, x1 = b->x + b->w, y1 = b->y + b->h;
            btn_quad(x0, y0, x1, y0 + bw);          /* top */
            btn_quad(x0, y1 - bw, x1, y1);          /* bottom */
            btn_quad(x0, y0, x0 + bw, y1);          /* left */
            btn_quad(x1 - bw, y0, x1, y1);          /* right */
        }
        g2_n[pass] = btn_count - g2_first[pass];
    }
    /* Group 3: labels (Vita only). */
    int g3_first = btn_count;
    for (int i = 0; i < c->n; i++) {
        const OnscreenButton *b = &c->b[i];
        if (!b->style && b->label)
            btn_label(b->label, b->x + b->w * 0.5f, b->y + b->h * 0.5f, px);
    }
    int g3_n = btn_count - g3_first;
    /* Groups 4a/4b: Android circle outlines + icons (+ the pill outline), idle
     * then pressed. Text is group 5. */
    int g4_first[2], g4_n[2];
    for (int pass = 0; pass < 2; pass++) {
        g4_first[pass] = btn_count;
        for (int i = 0; i < c->n; i++) {
            const OnscreenButton *b = &c->b[i];
            if (!b->style || (int)b->pressed != pass)
                continue;
            float cx = b->x + b->w * 0.5f, cy = b->y + b->h * 0.5f;
            if (b->icon != AND_ICON_NONE) {
                /* The ring is only on the round buttons (fire, aim, use, jump,
                 * sprint, reload, weapon). The hamburger, the stance figure
                 * and the joystick are bare in the reference -- no ring. */
                if (b->ring)
                    btn_circle_outline(cx, cy, b->w * 0.5f, abw);
                btn_icon(b->icon, cx, cy, b->w, px, b->kx, b->ky);
            } else if (b->pill) {
                float x0 = b->x, y0 = b->y, x1 = b->x + b->w, y1 = b->y + b->h;
                btn_quad(x0, y0, x1, y0 + abw);          /* top */
                btn_quad(x0, y1 - abw, x1, y1);          /* bottom */
                btn_quad(x0, y0, x0 + abw, y1);          /* left */
                btn_quad(x1 - abw, y0, x1, y1);          /* right */
            }
        }
        g4_n[pass] = btn_count - g4_first[pass];
    }
    /* Group 5: Android text labels ("Map", "Skip"), centred in the rect. */
    int g5_first = btn_count;
    for (int i = 0; i < c->n; i++) {
        const OnscreenButton *b = &c->b[i];
        if (!b->style || !b->text[0])
            continue;
        float tw = btn_text_w(b->text, px);
        float tx = b->x + (b->w - tw) * 0.5f;
        float ty = b->y + (b->h - 5.0f * px) * 0.5f;
        btn_text(b->text, tx, ty, px);
    }
    int g5_n = btn_count - g5_first;

    glEnableClientState(GL_VERTEX_ARRAY);
    if (g1_n) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g1_first * 2]);
        ptr_cache_reset();
        glColor4f(0.08f, 0.08f, 0.10f, 0.42f);
        glDrawArrays(GL_TRIANGLES, 0, g1_n);
    }
    if (g2_n[0]) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g2_first[0] * 2]);
        ptr_cache_reset();
        glColor4f(0.9f, 0.9f, 0.9f, 0.6f);        /* idle: light grey */
        glDrawArrays(GL_TRIANGLES, 0, g2_n[0]);
    }
    if (g2_n[1]) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g2_first[1] * 2]);
        ptr_cache_reset();
        glColor4f(1.0f, 0.9f, 0.2f, 0.95f);       /* pressed: yellow */
        glDrawArrays(GL_TRIANGLES, 0, g2_n[1]);
    }
    if (g3_n) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g3_first * 2]);
        ptr_cache_reset();
        glColor4f(1.0f, 1.0f, 1.0f, 0.95f);
        glDrawArrays(GL_TRIANGLES, 0, g3_n);
    }
    if (g4_n[0]) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g4_first[0] * 2]);
        ptr_cache_reset();
        glColor4f(1.0f, 1.0f, 1.0f, 0.55f);       /* Android idle: subtle white */
        glDrawArrays(GL_TRIANGLES, 0, g4_n[0]);
    }
    if (g4_n[1]) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g4_first[1] * 2]);
        ptr_cache_reset();
        glColor4f(1.0f, 1.0f, 1.0f, 0.90f);       /* Android pressed: brighter white */
        glDrawArrays(GL_TRIANGLES, 0, g4_n[1]);
    }
    if (g5_n) {
        glVertexPointer(2, GL_FLOAT, 0, &btn_verts[g5_first * 2]);
        ptr_cache_reset();
        glColor4f(1.0f, 1.0f, 1.0f, 0.85f);       /* Android text: plain white */
        glDrawArrays(GL_TRIANGLES, 0, g5_n);
    }
    glDisable(GL_BLEND);   /* leave blend off, as every 2D path here expects on entry */
    glColor4f(1, 1, 1, 1);
}
