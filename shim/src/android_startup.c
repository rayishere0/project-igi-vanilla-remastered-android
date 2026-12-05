/* Android startup sequence: splash screen + intro video, both skippable.
 *
 * Order: app launches -> splash (Ray's AKASH RAY </> DEVELOPER logo, fades
 * in, holds, fades out) -> intro video (the Project IGI intro cutscene,
 * warehouse / limo / prison / helicopter / PROJECT I.G.I. logo) -> the game
 * (main menu). Both files are app assets (platform/android/app/src/main/
 * assets/ splash.png + intro.mp4), not game data, so they ship in the APK.
 *
 * The Skip button is the SAME button/system as the in-game cutscene Skip
 * (Fix 2): the same button table, the same rect (android_skip_button_rect),
 * the same drawing (bk_buttons, style 1, thin white outline, plain white
 * text) and the same hit-test. The only difference is that during startup
 * the render queue is not running yet, so the button is submitted by
 * calling bk_buttons directly (after bk_params) instead of through
 * render_onscreen_buttons. Skip on the splash goes to the video; Skip on
 * the video goes to the game.
 *
 * Why this playback route: the engine's AVI/FFmpeg path is NOT built for
 * Android (cutscenes are skipped in Phase 1), so the video is decoded with
 * the Android NDK's MediaCodec (AMediaExtractor + AMediaCodec, the native
 * route) into RGBA pixels and drawn as a regular GL texture through gl4es
 * (the same fixed-function path as the splash). That keeps everything in
 * the game's own GL context, so the GL-drawn Skip button overlays the
 * video -- a MediaPlayer + SurfaceTexture would give an external OES
 * texture that gl4es's fixed-function pipeline cannot sample, and a
 * separate VideoView would put the video on top of the GL surface, hiding
 * the GL Skip button. Audio is decoded by the same MediaCodec and played
 * through SDL audio (SDL_QueueAudio).
 *
 * Runs on the game/main thread inside the first platform_set_video_mode,
 * after the GL context is created and before the game shows its menu. The
 * context is made current here (platform_gl_init) and released afterwards
 * (platform_gl_release) so the render thread can take it. */

#if defined(__ANDROID__)

#include "android_startup.h"
#include "platform.h"          /* platform_gl_init/release, drawable size, swap */
#include <GL/gl.h>
#include "render_backend.h"    /* bk_params, bk_buttons, FrameParams, ButtonsCmd */
#include "runtime.h"           /* rt_log */
#include <SDL.h>
#include <SDL_system.h>        /* SDL_AndroidGetActivity, SDL_AndroidGetJNIEnv */
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <jni.h>
#include <math.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ANDROID_STARTUP_SPLASH_ASSET "splash.png"
#define ANDROID_STARTUP_VIDEO_ASSET "intro.mp4"

/* Splash timing (ms): fade in, hold, fade out. ~2.8 s total if not skipped. */
#define SPLASH_FADE_MS 800
#define SPLASH_HOLD_MS 1200

static int startup_done;
static int startup_dw, startup_dh;   /* drawable size for this run */

/* ---- small helpers ------------------------------------------------------- */

/* Monotonic milliseconds (SDL's tick count). */
static uint64_t startup_now_ms(void)
{
    return SDL_GetTicks64();
}

static float startup_clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* Draw a textured quad (a whole texture, or a sub-rect via uvs) at drawable
 * pixels, y-down, with the given alpha. The texture's first row in memory
 * is the image's top row, so v=0 is the top of the image (matching y-down). */
static void startup_draw_texture(GLuint tex, float x, float y, float w, float h, float alpha)
{
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_ALPHA_TEST);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, (GLdouble)startup_dw, (GLdouble)startup_dh, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glColor4f(1.0f, 1.0f, 1.0f, alpha);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    /* Triangle-strip order must be TL, BL, TR, BR. The old TL, TR, BR, BL
     * order makes triangles {TL,TR,BR} and {TR,BR,BL}, which leave the left
     * triangle (TL, BL, centre) uncovered -- the black triangle on the left
     * of the video frame. (The splash uses this too, but its background is
     * black, so the missing triangle was invisible there.) */
    GLfloat v[8] = { x, y, x, y + h, x + w, y, x + w, y + h };
    GLfloat uv[8] = { 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f };
    glVertexPointer(2, GL_FLOAT, 0, v);
    glTexCoordPointer(2, GL_FLOAT, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_TEXTURE_2D);
}

/* Upload RGBA pixels as a GL texture (linear, clamped). Returns 0 on failure. */
static GLuint startup_upload_texture(const uint8_t *rgba, int w, int h)
{
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex)
        return 0;
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

/* Draw the Skip button for this frame (the same button as the in-game
 * cutscene Skip). bk_buttons needs the frame params set first. */
static void startup_draw_skip(int pressed)
{
    bk_invalidate_state();
    FrameParams fp;
    memset(&fp, 0, sizeof(fp));
    fp.rt_w = fp.fb_w = startup_dw;
    fp.rt_h = fp.fb_h = startup_dh;
    fp.vp_x = 0;
    fp.vp_y = 0;
    fp.vp_w = startup_dw;
    fp.vp_h = startup_dh;
    bk_params(&fp);
    ButtonsCmd c;
    android_skip_buttons_cmd(&c, pressed);
    bk_buttons(&c);
}

/* ---- input: pump SDL events, track Skip ---------------------------------- */

/* Pumps SDL events for one startup frame. Returns 1 to quit the startup
 * entirely (the app is being closed), 0 to keep going. Sets *skip to 1 when
 * the player tapped the Skip button (finger down inside its rect). */
static int startup_pump_events(int *skip, int *skip_held)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_QUIT:
        case SDL_APP_TERMINATING:
            return 1;
        case SDL_FINGERDOWN: {
            float sx, sy, sw, sh;
            android_skip_button_rect(&sx, &sy, &sw, &sh);
            float x = ev.tfinger.x * (float)startup_dw;
            float y = ev.tfinger.y * (float)startup_dh;
            if (x >= sx && x < sx + sw && y >= sy && y < sy + sh) {
                *skip = 1;
                *skip_held = 1;
            }
            break;
        }
        case SDL_FINGERUP:
            *skip_held = 0;
            break;
        default:
            break;
        }
    }
    return 0;
}

/* ---- splash: decode the PNG with BitmapFactory (JNI) --------------------- */

/* Decode an asset PNG to RGBA pixels (R,G,B,A in memory order) via Android's
 * BitmapFactory. The tree has no PNG decoder of its own, so this is the
 * built-in route. Returns 1 on success (caller frees *out_rgba). */
static int startup_decode_png(const char *asset, uint8_t **out_rgba, int *out_w, int *out_h)
{
    JNIEnv *env = SDL_AndroidGetJNIEnv();
    jobject activity = SDL_AndroidGetActivity();
    if (!env || !activity)
        return 0;
    jobject assets = NULL, stream = NULL, bitmap = NULL;
    jintArray arr = NULL;
    uint8_t *rgba = NULL;
    int ok = 0;

    jclass act_cls = (*env)->GetObjectClass(env, activity);
    if (!act_cls)
        goto done;
    jmethodID get_assets = (*env)->GetMethodID(env, act_cls, "getAssets",
                                               "()Landroid/content/res/AssetManager;");
    if (!get_assets)
        goto done;
    assets = (*env)->CallObjectMethod(env, activity, get_assets);
    if (!assets || (*env)->ExceptionCheck(env))
        goto done;
    jclass am_cls = (*env)->GetObjectClass(env, assets);
    jmethodID open = (*env)->GetMethodID(env, am_cls, "open",
                                          "(Ljava/lang/String;)Ljava/io/InputStream;");
    if (!open)
        goto done;
    jstring name = (*env)->NewStringUTF(env, asset);
    if (!name)
        goto done;
    stream = (*env)->CallObjectMethod(env, assets, open, name);
    (*env)->DeleteLocalRef(env, name);
    if (!stream || (*env)->ExceptionCheck(env))
        goto done;
    jclass bf_cls = (*env)->FindClass(env, "android/graphics/BitmapFactory");
    if (!bf_cls)
        goto done;
    jmethodID decode = (*env)->GetStaticMethodID(env, bf_cls, "decodeStream",
                                                 "(Ljava/io/InputStream;)Landroid/graphics/Bitmap;");
    if (!decode)
        goto done;
    bitmap = (*env)->CallStaticObjectMethod(env, bf_cls, decode, stream);
    if (!bitmap || (*env)->ExceptionCheck(env))
        goto done;
    jclass bmp_cls = (*env)->GetObjectClass(env, bitmap);
    jmethodID get_w = (*env)->GetMethodID(env, bmp_cls, "getWidth", "()I");
    jmethodID get_h = (*env)->GetMethodID(env, bmp_cls, "getHeight", "()I");
    jmethodID get_px = (*env)->GetMethodID(env, bmp_cls, "getPixels", "([IIIIIII)V");
    if (!get_w || !get_h || !get_px)
        goto done;
    int w = (*env)->CallIntMethod(env, bitmap, get_w);
    int h = (*env)->CallIntMethod(env, bitmap, get_h);
    if (w <= 0 || h <= 0)
        goto done;
    arr = (*env)->NewIntArray(env, w * h);
    if (!arr)
        goto done;
    (*env)->CallVoidMethod(env, bitmap, get_px, arr, 0, w, 0, 0, w, h);
    if ((*env)->ExceptionCheck(env))
        goto done;
    jint *px = (*env)->GetIntArrayElements(env, arr, NULL);
    if (!px)
        goto done;
    rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
    if (!rgba) {
        (*env)->ReleaseIntArrayElements(env, arr, px, JNI_ABORT);
        goto done;
    }
    /* Bitmap pixels are ARGB (A in bits 24-31); GL wants R,G,B,A in memory
     * order, which on little-endian ARM is R | G<<8 | B<<16 | A<<24. */
    for (int i = 0; i < w * h; i++) {
        uint32_t a = (uint32_t)px[i];
        uint32_t r = (a >> 16) & 0xffu, g = (a >> 8) & 0xffu, b = a & 0xffu, al = (a >> 24) & 0xffu;
        ((uint32_t *)rgba)[i] = r | (g << 8) | (b << 16) | (al << 24);
    }
    (*env)->ReleaseIntArrayElements(env, arr, px, JNI_ABORT);
    *out_rgba = rgba;
    *out_w = w;
    *out_h = h;
    rgba = NULL;
    ok = 1;
done:
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    if (arr)
        (*env)->DeleteLocalRef(env, arr);
    if (bitmap)
        (*env)->DeleteLocalRef(env, bitmap);
    if (stream) {
        jclass is_cls = (*env)->GetObjectClass(env, stream);
        jmethodID close = (*env)->GetMethodID(env, is_cls, "close", "()V");
        if (close)
            (*env)->CallVoidMethod(env, stream, close);
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, stream);
    }
    if (assets)
        (*env)->DeleteLocalRef(env, assets);
    free(rgba);
    return ok;
}

/* ---- intro video: MediaCodec decode to RGBA + SDL audio ------------------ */

/* Colour formats the decoder may report (OMX values). The flexible format
 * (0x7F420888) is what most Android H.264 decoders report; on the hardware
 * decoders in these phones it is NV12, so it is treated as semi-planar. */
#define COLOR_FORMAT_YUV420_PLANAR 19
#define COLOR_FORMAT_YUV420_PACKED_PLANAR 20
#define COLOR_FORMAT_YUV420_SEMI_PLANAR 21
#define COLOR_FORMAT_YUV420_FLEXIBLE 0x7F420888

typedef struct AndroidVideo {
    AMediaExtractor *ex;
    AMediaCodec *vcodec, *acodec;
    int vtrack, atrack;
    int vw, vh;              /* coded video size */
    int vstride, vslice_h;   /* luma stride / slice height */
    int color_format;
    int64_t duration_us;
    SDL_AudioDeviceID audio_dev;
    int audio_shared;            /* feeding the game's device via dsound_intro_feed (never close it) */
    int audio_open_tried;        /* the device open was attempted once; do not retry every drain */
    int audio_rate, audio_channels, audio_float;
    SDL_AudioSpec audio_have;    /* device format actually obtained */
    SDL_AudioCVT audio_cvt;      /* decoder PCM -> device format */
    int audio_cvt_built;         /* 1 if audio_cvt converts (specs differ) */
    int audio_queued;            /* audio buffers queued to SDL (diagnostic) */
    int video_eos, audio_eos, video_input_eos, audio_input_eos;
    uint8_t *rgba;           /* vw x vh RGBA frame buffer */
    GLuint tex;              /* GL texture holding the current frame */
    uint64_t start_ms;       /* when playback started (PTS pacing) */
} AndroidVideo;

static uint8_t startup_clamp_u8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* BT.601 limited-range YUV420 -> RGBA. up/vp are the chroma planes (for
 * NV12, up is the interleaved U,V plane and vp is unused); uvstride is the
 * chroma plane stride. */
static void startup_yuv_to_rgba(const uint8_t *yp, int ystride,
                                const uint8_t *up, const uint8_t *vp, int uvstride,
                                int w, int h, uint8_t *rgba, int nv12)
{
    for (int j = 0; j < h; j++) {
        const uint8_t *yrow = yp + (size_t)j * (size_t)ystride;
        uint32_t *orow = (uint32_t *)(rgba + (size_t)j * (size_t)w * 4);
        int uvj = j >> 1;
        for (int i = 0; i < w; i++) {
            int u, v;
            if (nv12) {
                const uint8_t *uvrow = up + (size_t)uvj * (size_t)uvstride;
                int uvi = (i >> 1) * 2;
                u = uvrow[uvi];
                v = uvrow[uvi + 1];
            } else {
                u = up[(size_t)uvj * (size_t)uvstride + (i >> 1)];
                v = vp[(size_t)uvj * (size_t)uvstride + (i >> 1)];
            }
            int c = (int)yrow[i] - 16, d = u - 128, e = v - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;
            orow[i] = (uint32_t)startup_clamp_u8(r) |
                      ((uint32_t)startup_clamp_u8(g) << 8) |
                      ((uint32_t)startup_clamp_u8(b) << 16) | (0xffu << 24);
        }
    }
}

/* Open the asset's file descriptor via the NDK asset manager. The MP4 is
 * stored uncompressed in the APK (aapt2 does not compress .mp4), so this
 * gives a real fd for the extractor. Returns 1 on success. */
static int startup_asset_fd(const char *asset, int *out_fd, int64_t *out_off, int64_t *out_len)
{
    JNIEnv *env = SDL_AndroidGetJNIEnv();
    jobject activity = SDL_AndroidGetActivity();
    if (!env || !activity)
        return 0;
    jclass act_cls = (*env)->GetObjectClass(env, activity);
    if (!act_cls)
        return 0;
    jmethodID get_assets = (*env)->GetMethodID(env, act_cls, "getAssets",
                                               "()Landroid/content/res/AssetManager;");
    if (!get_assets)
        return 0;
    jobject assets = (*env)->CallObjectMethod(env, activity, get_assets);
    if (!assets || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
        return 0;
    }
    AAssetManager *mgr = AAssetManager_fromJava(env, assets);
    int ok = 0;
    if (mgr) {
        AAsset *a = AAssetManager_open(mgr, asset, AASSET_MODE_UNKNOWN);
        if (a) {
            off64_t off = 0, len = 0;
            int fd = AAsset_openFileDescriptor(a, &off, &len);
            if (fd >= 0) {
                *out_fd = fd;
                *out_off = (int64_t)off;
                *out_len = (int64_t)len;
                ok = 1;
            }
            AAsset_close(a);
        }
    }
    (*env)->DeleteLocalRef(env, assets);
    return ok;
}

/* Feed one sample from the extractor into the codec that owns its track. The
 * extractor's current sample belongs to one track; that codec gets the data.
 * Returns 1 if a sample was fed (or an EOS was sent), 0 if nothing to do. */
static int startup_video_feed(AndroidVideo *vid)
{
    if (vid->video_input_eos && vid->audio_input_eos)
        return 0;
    ssize_t track = AMediaExtractor_getSampleTrackIndex(vid->ex);
    if (track < 0) {
        /* No more samples: end of stream on both codecs. */
        if (!vid->video_input_eos && vid->vcodec) {
            ssize_t in = AMediaCodec_dequeueInputBuffer(vid->vcodec, 0);
            if (in >= 0) {
                AMediaCodec_queueInputBuffer(vid->vcodec, (size_t)in, 0, 0, 0,
                                            AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                vid->video_input_eos = 1;
            }
        }
        if (!vid->audio_input_eos && vid->acodec) {
            ssize_t in = AMediaCodec_dequeueInputBuffer(vid->acodec, 0);
            if (in >= 0) {
                AMediaCodec_queueInputBuffer(vid->acodec, (size_t)in, 0, 0, 0,
                                            AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                vid->audio_input_eos = 1;
            }
        }
        return vid->video_input_eos || vid->audio_input_eos;
    }
    AMediaCodec *codec = NULL;
    int *eos_flag = NULL;
    if (track == vid->vtrack) {
        codec = vid->vcodec;
        eos_flag = &vid->video_input_eos;
    } else if (track == vid->atrack) {
        codec = vid->acodec;
        eos_flag = &vid->audio_input_eos;
    } else {
        AMediaExtractor_advance(vid->ex);
        return 1;
    }
    if (!codec || *eos_flag) {
        AMediaExtractor_advance(vid->ex);
        return 1;
    }
    ssize_t in = AMediaCodec_dequeueInputBuffer(codec, 0);
    if (in < 0)
        return 0;   /* no input buffer free yet; retry next frame */
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(codec, (size_t)in, &cap);
    if (!buf)
        return 0;
    ssize_t n = AMediaExtractor_readSampleData(vid->ex, buf, cap);
    if (n < 0) {
        AMediaCodec_queueInputBuffer(codec, (size_t)in, 0, 0, 0,
                                    AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        *eos_flag = 1;
        return 1;
    }
    int64_t t = AMediaExtractor_getSampleTime(vid->ex);
    uint32_t flags = AMediaExtractor_getSampleFlags(vid->ex);
    AMediaCodec_queueInputBuffer(codec, (size_t)in, 0, (size_t)n, (uint64_t)t, flags);
    AMediaExtractor_advance(vid->ex);
    return 1;
}

/* Open the video (and its audio) for decoding. Returns 1 on success. */
static int startup_video_open(AndroidVideo *vid)
{
    memset(vid, 0, sizeof(*vid));
    vid->vtrack = vid->atrack = -1;
    int fd = -1;
    int64_t off = 0, len = 0;
    if (!startup_asset_fd(ANDROID_STARTUP_VIDEO_ASSET, &fd, &off, &len)) {
        rt_log("startup: intro.mp4 has no file descriptor (is it compressed in the APK?)");
        return 0;
    }
    vid->ex = AMediaExtractor_new();
    if (!vid->ex || AMediaExtractor_setDataSourceFd(vid->ex, fd, off, len) != AMEDIA_OK)
        goto fail;
    size_t n = AMediaExtractor_getTrackCount(vid->ex);
    /* Log the scan: the 51 s logcat proved the intro audio device is
     * never even opened, with no audio log line at all -- so the break
     * is upstream of the device open, in the track / decoder setup.
     * These lines name the exact step on the next run (track count,
     * each track's mime, whether an audio track was found). */
    rt_log("startup: intro.mp4 has %zu tracks", n);
    for (size_t i = 0; i < n; i++) {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(vid->ex, i);
        if (!fmt) {
            rt_log("startup: intro track %zu: no format", i);
            continue;
        }
        const char *mime = NULL;
        AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime);
        rt_log("startup: intro track %zu: mime %s", i, mime ? mime : "(none)");
        if (mime && strncmp(mime, "video/", 6) == 0 && vid->vtrack < 0)
            vid->vtrack = (int)i;
        else if (mime && strncmp(mime, "audio/", 6) == 0 && vid->atrack < 0)
            vid->atrack = (int)i;
        else if (vid->atrack < 0) {
            /* Fallback: do not assume the mime names the audio track.
             * The extractor may return a non-standard mime, or no mime
             * at all, for the audio track. An audio track carries a
             * sample rate + channel count; a video track does not -- so
             * that identifies it even when the mime does not. */
            int32_t rate = 0, ch = 0;
            if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate) && rate > 0 &&
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch) && ch > 0)
                vid->atrack = (int)i;
        }
        int64_t dur = 0;
        if (AMediaFormat_getInt64(fmt, AMEDIAFORMAT_KEY_DURATION, &dur) && dur > vid->duration_us)
            vid->duration_us = dur;
        AMediaFormat_delete(fmt);
    }
    if (vid->atrack >= 0)
        rt_log("startup: intro audio track %d found", vid->atrack);
    else
        rt_log("startup: intro.mp4 has no audio track (video will play silent)");
    if (vid->vtrack < 0) {
        rt_log("startup: intro.mp4 has no video track");
        goto fail;
    }
    AMediaExtractor_selectTrack(vid->ex, (size_t)vid->vtrack);
    AMediaFormat *vfmt = AMediaExtractor_getTrackFormat(vid->ex, (size_t)vid->vtrack);
    if (!vfmt)
        goto fail;
    const char *vmime = NULL;
    AMediaFormat_getString(vfmt, AMEDIAFORMAT_KEY_MIME, &vmime);
    if (!vmime)
        goto fail;
    vid->vcodec = AMediaCodec_createDecoderByType(vmime);
    if (!vid->vcodec || AMediaCodec_configure(vid->vcodec, vfmt, NULL, NULL, 0) != AMEDIA_OK ||
        AMediaCodec_start(vid->vcodec) != AMEDIA_OK)
        goto fail;
    int32_t w = 0, h = 0;
    AMediaFormat_getInt32(vfmt, AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(vfmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
    vid->vw = w;
    vid->vh = h;
    AMediaFormat_delete(vfmt);
    vfmt = NULL;
    if (vid->vw <= 0 || vid->vh <= 0)
        goto fail;
    vid->rgba = (uint8_t *)malloc((size_t)vid->vw * (size_t)vid->vh * 4);
    if (!vid->rgba)
        goto fail;
    if (vid->atrack >= 0) {
        AMediaExtractor_selectTrack(vid->ex, (size_t)vid->atrack);
        AMediaFormat *afmt = AMediaExtractor_getTrackFormat(vid->ex, (size_t)vid->atrack);
        const char *amime = NULL;
        if (afmt) {
            AMediaFormat_getString(afmt, AMEDIAFORMAT_KEY_MIME, &amime);
            /* Seed the audio spec from the track now, so the device open
             * and the CVT use the real rate/channels even if the decoder's
             * OUTPUT_FORMAT_CHANGED has not fired when the first buffer
             * arrives (that event is the only other place that sets
             * these). The decoder outputs the rate/channels it decodes.
             * (PCM_ENCODING is not read here -- the track is encoded AAC,
             * not PCM; the float flag comes from the output format.) */
            int32_t rate = 0, ch = 0;
            if (AMediaFormat_getInt32(afmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate) && rate > 0)
                vid->audio_rate = rate;
            if (AMediaFormat_getInt32(afmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch) && ch > 0)
                vid->audio_channels = ch;
        }
        if (amime) {
            vid->acodec = AMediaCodec_createDecoderByType(amime);
            if (vid->acodec && (AMediaCodec_configure(vid->acodec, afmt, NULL, NULL, 0) != AMEDIA_OK ||
                                AMediaCodec_start(vid->acodec) != AMEDIA_OK)) {
                AMediaCodec_delete(vid->acodec);
                vid->acodec = NULL;
            }
        }
        if (afmt)
            AMediaFormat_delete(afmt);
        if (!vid->acodec)
            rt_log("startup: intro audio unavailable (video will play silent)");
        else
            rt_log("startup: intro audio decoder created (%s, %d Hz, %d ch)",
                   amime ? amime : "(unknown mime)", vid->audio_rate, vid->audio_channels);
    }
    return 1;
fail:
    if (vfmt)
        AMediaFormat_delete(vfmt);
    if (vid->vcodec) {
        AMediaCodec_stop(vid->vcodec);
        AMediaCodec_delete(vid->vcodec);
        vid->vcodec = NULL;
    }
    if (vid->acodec) {
        AMediaCodec_stop(vid->acodec);
        AMediaCodec_delete(vid->acodec);
        vid->acodec = NULL;
    }
    if (vid->ex) {
        AMediaExtractor_delete(vid->ex);
        vid->ex = NULL;
    }
    free(vid->rgba);
    vid->rgba = NULL;
    return 0;
}

/* Close the video, freeing the codec, the audio device and the GL texture. */
static void startup_video_close(AndroidVideo *vid)
{
    /* Diagnostic: the decoder ran but no audio ever reached SDL (device
     * open failed, or the decoder produced nothing). Also fires if the
     * video was skipped in the first second, so treat it as a hint, not
     * proof. */
    if (vid->acodec && vid->audio_queued == 0)
        rt_log("startup: intro audio never flowed (decoder ran, 0 buffers queued)");
    if (vid->audio_shared)
        dsound_intro_flush();
    if (vid->audio_dev) {
        SDL_CloseAudioDevice(vid->audio_dev);
        vid->audio_dev = 0;
    }
    if (vid->tex) {
        glDeleteTextures(1, &vid->tex);
        vid->tex = 0;
    }
    if (vid->vcodec) {
        AMediaCodec_stop(vid->vcodec);
        AMediaCodec_delete(vid->vcodec);
        vid->vcodec = NULL;
    }
    if (vid->acodec) {
        AMediaCodec_stop(vid->acodec);
        AMediaCodec_delete(vid->acodec);
        vid->acodec = NULL;
    }
    if (vid->ex) {
        AMediaExtractor_delete(vid->ex);
        vid->ex = NULL;
    }
    free(vid->rgba);
    vid->rgba = NULL;
}

/* Drain decoded audio into SDL. Opens the SDL audio device on the first
 * frame, from the decoder's output format (authoritative). */
static void startup_video_drain_audio(AndroidVideo *vid)
{
    if (!vid->acodec || vid->audio_eos) {
        /* One-time: the drain ran with no audio decoder, so no device
         * will ever open. The open-time logs above say why (no audio
         * track / decoder failed); this confirms the drain itself is
         * reached every loop iteration. */
        static int logged = 0;
        if (!logged && !vid->acodec) {
            logged = 1;
            rt_log("startup: intro audio drain: no audio decoder");
        }
        return;
    }
    for (int i = 0; i < 8; i++) {
        AMediaCodecBufferInfo info;
        ssize_t out = AMediaCodec_dequeueOutputBuffer(vid->acodec, &info, 0);
        if (out == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *fmt = AMediaCodec_getOutputFormat(vid->acodec);
            if (fmt) {
                int32_t rate = 0, ch = 0, enc = 0;
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate);
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch);
                if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_PCM_ENCODING, &enc))
                    vid->audio_float = (enc == 4);   /* ENCODING_PCM_FLOAT */
                if (rate > 0)
                    vid->audio_rate = rate;
                if (ch > 0)
                    vid->audio_channels = ch;
                AMediaFormat_delete(fmt);
            }
            continue;
        }
        if (out < 0)
            return;
        int is_eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        size_t sz = 0;
        uint8_t *buf = AMediaCodec_getOutputBuffer(vid->acodec, (size_t)out, &sz);
        if (buf && info.size > 0) {
            if (!vid->audio_dev && !vid->audio_shared && !vid->audio_open_tried) {
                /* The audio device is opened at most once. The old code
                 * retried SDL_OpenAudioDevice on every audio buffer, and
                 * the failure ("Audio device already open") spammed
                 * hundreds of times through the video. Prefer the game's
                 * device: dsound already owns the one SDL device on
                 * Android, with a callback, so a second
                 * SDL_OpenAudioDevice can never succeed -- and
                 * SDL_QueueAudio on a callback device would fail too.
                 * The intro feeds dsound's mixer instead (shared). */
                vid->audio_open_tried = 1;
                SDL_AudioDeviceID game_dev = dsound_audio_device(&vid->audio_have);
                if (game_dev) {
                    vid->audio_shared = 1;
                    rt_log("startup: intro audio using shared game device (%d Hz, %d ch, fmt %d)",
                           (int)vid->audio_have.freq, (int)vid->audio_have.channels,
                           (int)vid->audio_have.format);
                    SDL_PauseAudioDevice(game_dev, 0);   /* make sure it is running */
                } else {
                    /* No game device yet: open our own, once only,
                     * letting SDL negotiate (the decoder's exact
                     * rate/format is not always available on Android). */
                    SDL_AudioSpec want;
                    memset(&want, 0, sizeof(want));
                    want.freq = vid->audio_rate > 0 ? vid->audio_rate : 44100;
                    want.format = AUDIO_S16SYS;
                    want.channels = (uint8_t)(vid->audio_channels > 0 ? vid->audio_channels : 2);
                    want.samples = 4096;
                    vid->audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &vid->audio_have,
                        SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_FORMAT_CHANGE |
                        SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
                    if (!vid->audio_dev) {
                        rt_log("startup: SDL_OpenAudioDevice failed: %s", SDL_GetError());
                    } else {
                        rt_log("startup: intro audio device: %d Hz, %d ch, fmt %d (decoder %d Hz, %d ch)",
                               (int)vid->audio_have.freq, (int)vid->audio_have.channels,
                               (int)vid->audio_have.format,
                               vid->audio_rate, vid->audio_channels);
                        SDL_PauseAudioDevice(vid->audio_dev, 0);
                    }
                }
                if (vid->audio_dev || vid->audio_shared) {
                    /* Build the decoder-PCM -> device-format conversion.
                     * The decoder gives s16 (or float, converted to s16
                     * below) at audio_rate/audio_channels; the device may
                     * have given back something else (the shared device
                     * is float). */
                    int src_rate = vid->audio_rate > 0 ? vid->audio_rate : 44100;
                    int src_ch = vid->audio_channels > 0 ? vid->audio_channels : 2;
                    memset(&vid->audio_cvt, 0, sizeof(vid->audio_cvt));
                    int cvt = SDL_BuildAudioCVT(&vid->audio_cvt, AUDIO_S16SYS, (Uint8)src_ch, src_rate,
                                                vid->audio_have.format,
                                                vid->audio_have.channels, vid->audio_have.freq);
                    vid->audio_cvt_built = (cvt == 1);
                    if (cvt < 0)
                        rt_log("startup: SDL_BuildAudioCVT failed: %s", SDL_GetError());
                }
            }
            if (vid->audio_dev || vid->audio_shared) {
                const uint8_t *pcm = buf + info.offset;
                uint32_t pcm_len = (uint32_t)info.size;
                int16_t *tmp = NULL;
                if (vid->audio_float) {
                    /* float PCM -> s16 (AAC decoders normally give s16). */
                    int frames = info.size / 4;
                    tmp = (int16_t *)malloc((size_t)frames * sizeof(int16_t));
                    if (tmp) {
                        const float *f = (const float *)(buf + info.offset);
                        for (int k = 0; k < frames; k++) {
                            float s = f[k] * 32767.0f;
                            tmp[k] = s < -32768.0f ? -32768 : s > 32767.0f ? 32767 : (int16_t)s;
                        }
                        pcm = (const uint8_t *)tmp;
                        pcm_len = (uint32_t)frames * sizeof(int16_t);
                    } else {
                        pcm_len = 0;
                    }
                }
                if (pcm_len > 0) {
                    /* Convert decoder PCM to the device's format. */
                    const uint8_t *out_pcm = pcm;
                    uint32_t out_len = pcm_len;
                    uint8_t *conv = NULL;
                    if (vid->audio_cvt_built) {
                        uint32_t cap = pcm_len * (uint32_t)vid->audio_cvt.len_mult;
                        conv = (uint8_t *)malloc(cap);
                        if (conv) {
                            vid->audio_cvt.buf = conv;
                            vid->audio_cvt.len = (int)pcm_len;
                            memcpy(conv, pcm, pcm_len);
                            if (SDL_ConvertAudio(&vid->audio_cvt) == 0) {
                                out_pcm = conv;
                                out_len = (uint32_t)vid->audio_cvt.len_cvt;
                            } else {
                                out_len = 0;
                            }
                            vid->audio_cvt.buf = NULL;
                        } else {
                            out_len = 0;
                        }
                    }
                    if (out_len > 0) {
                        if (vid->audio_shared) {
                            /* The shared device takes float stereo at its
                             * rate: hand the converted PCM to dsound's
                             * mixer (it owns the only SDL device). The
                             * CVT above converted s16 to the shared
                             * device's format (float); if no CVT was
                             * needed, the PCM is still s16 and is
                             * converted here. */
                            const float *fpcm = NULL;
                            int fframes = 0;
                            float *ftmp = NULL;
                            int ch = vid->audio_have.channels > 0 ? vid->audio_have.channels : 2;
                            if (vid->audio_cvt_built && vid->audio_have.format == AUDIO_F32SYS) {
                                fpcm = (const float *)out_pcm;
                                fframes = (int)(out_len / (sizeof(float) * (size_t)ch));
                            } else {
                                int total = (int)(out_len / sizeof(int16_t));
                                ftmp = (float *)malloc((size_t)total * sizeof(float));
                                if (ftmp) {
                                    const int16_t *s16 = (const int16_t *)out_pcm;
                                    for (int k = 0; k < total; k++)
                                        ftmp[k] = (float)s16[k] * (1.0f / 32768.0f);
                                    fpcm = ftmp;
                                    fframes = total / ch;
                                }
                            }
                            if (fpcm && fframes > 0) {
                                dsound_intro_feed(fpcm, fframes);
                                vid->audio_queued++;
                            }
                            free(ftmp);
                        } else if (vid->audio_dev) {
                            SDL_QueueAudio(vid->audio_dev, out_pcm, out_len);
                            vid->audio_queued++;
                        }
                    }
                    free(conv);
                    if (vid->audio_queued == 1)
                        rt_log("startup: intro audio flowing (%d Hz)", vid->audio_rate);
                }
                free(tmp);
            }
        }
        AMediaCodec_releaseOutputBuffer(vid->acodec, (size_t)out, false);
        if (is_eos) {
            vid->audio_eos = 1;
            return;
        }
    }
}

/* Drain decoded video. If a frame is ready, convert it to RGBA and upload it
 * to the GL texture; returns the frame's presentation time (us) or -1 if no
 * frame was ready. Sets *eos when the video stream ended. */
static int64_t startup_video_drain_frame(AndroidVideo *vid, int *eos)
{
    if (!vid->vcodec || vid->video_eos)
        return -1;
    int64_t pts = -1;
    for (int i = 0; i < 4; i++) {
        AMediaCodecBufferInfo info;
        ssize_t out = AMediaCodec_dequeueOutputBuffer(vid->vcodec, &info, 0);
        if (out == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *fmt = AMediaCodec_getOutputFormat(vid->vcodec);
            if (fmt) {
                int32_t stride = 0, slice = 0, cf = 0;
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_STRIDE, &stride);
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &slice);
                AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &cf);
                if (stride > 0)
                    vid->vstride = stride;
                if (slice > 0)
                    vid->vslice_h = slice;
                if (cf != 0)
                    vid->color_format = cf;
                AMediaFormat_delete(fmt);
            }
            continue;
        }
        if (out < 0)
            return pts;
        int is_eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        size_t sz = 0;
        uint8_t *buf = AMediaCodec_getOutputBuffer(vid->vcodec, (size_t)out, &sz);
        if (buf && info.size > 0) {
            int stride = vid->vstride > 0 ? vid->vstride : vid->vw;
            int nv12 = (vid->color_format == COLOR_FORMAT_YUV420_SEMI_PLANAR ||
                        vid->color_format == COLOR_FORMAT_YUV420_FLEXIBLE || vid->color_format == 0);
            const uint8_t *up = buf + (size_t)stride * (size_t)(vid->vslice_h > 0 ? vid->vslice_h : vid->vh);
            const uint8_t *vp = NULL;
            int uvstride = nv12 ? stride : stride / 2;
            if (!nv12) {
                /* Planar: U then V (I420), or V then U (YV12 / packed planar). */
                int half_h = (vid->vslice_h > 0 ? vid->vslice_h : vid->vh) / 2;
                if (vid->color_format == COLOR_FORMAT_YUV420_PACKED_PLANAR) {
                    vp = up;
                    up = up + (size_t)uvstride * (size_t)half_h;
                } else {
                    vp = up + (size_t)uvstride * (size_t)half_h;
                }
            }
            startup_yuv_to_rgba(buf, stride, up, vp, uvstride, vid->vw, vid->vh, vid->rgba, nv12);
            if (!vid->tex) {
                vid->tex = startup_upload_texture(vid->rgba, vid->vw, vid->vh);
            } else {
                glBindTexture(GL_TEXTURE_2D, vid->tex);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, vid->vw, vid->vh, GL_RGBA, GL_UNSIGNED_BYTE, vid->rgba);
                glBindTexture(GL_TEXTURE_2D, 0);
            }
            pts = info.presentationTimeUs;
        }
        AMediaCodec_releaseOutputBuffer(vid->vcodec, (size_t)out, false);
        if (is_eos) {
            vid->video_eos = 1;
            *eos = 1;
            return pts;
        }
    }
    return pts;
}

/* ---- phases -------------------------------------------------------------- */

/* Splash: fade the logo in, hold, fade out. Returns 1 if the app is being
 * closed (quit the whole startup), 0 to go on to the video. */
static int startup_run_splash(void)
{
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (!startup_decode_png(ANDROID_STARTUP_SPLASH_ASSET, &rgba, &w, &h)) {
        rt_log("startup: splash.png could not be decoded; skipping the splash");
        return 0;
    }
    GLuint tex = startup_upload_texture(rgba, w, h);
    free(rgba);
    if (!tex)
        return 0;
    /* Fit the logo inside the drawable, preserving its aspect (it is square,
     * 1254x1254), centred on black, with a margin so it is not edge-to-edge. */
    float scale = startup_clampf(fminf((float)startup_dw * 0.9f / (float)w,
                                        (float)startup_dh * 0.9f / (float)h),
                                  0.0f, 1e9f);
    float dw = (float)w * scale, dh = (float)h * scale;
    float x = (float)(startup_dw - dw) * 0.5f, y = (float)(startup_dh - dh) * 0.5f;
    uint64_t t0 = startup_now_ms();
    int skip = 0, skip_held = 0, quit = 0;
    while (!skip && !quit) {
        uint64_t el = startup_now_ms() - t0;
        float alpha;
        if (el < SPLASH_FADE_MS)
            alpha = (float)el / (float)SPLASH_FADE_MS;
        else if (el < SPLASH_FADE_MS + SPLASH_HOLD_MS)
            alpha = 1.0f;
        else if (el < 2 * SPLASH_FADE_MS + SPLASH_HOLD_MS)
            alpha = 1.0f - (float)(el - SPLASH_FADE_MS - SPLASH_HOLD_MS) / (float)SPLASH_FADE_MS;
        else
            break;
        quit = startup_pump_events(&skip, &skip_held);
        glViewport(0, 0, startup_dw, startup_dh);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        startup_draw_texture(tex, x, y, dw, dh, alpha);
        startup_draw_skip(skip_held);
        platform_swap();
        SDL_Delay(16);
    }
    glDeleteTextures(1, &tex);
    return quit;
}

/* Intro video: decode and play it full-screen until it ends or Skip is
 * tapped. Returns 1 if the app is being closed, 0 to go on to the game. */
static int startup_run_video(void)
{
    AndroidVideo vid;
    if (!startup_video_open(&vid)) {
        rt_log("startup: intro video unavailable; skipping to the game");
        return 0;
    }
    /* Fit the whole movie inside the phone panel (pillarbox), preserving
     * the movie's aspect. The intro is a 4:3 cinematic; cover (fmaxf)
     * would scale it to fill the panel and crop the top and bottom --
     * 360 of 1080 rows on a 2400x1080 phone -- cutting into the logo and
     * any subtitles. Pillarbox side bars are the correct framing for a
     * 4:3 movie on a 16:9 phone (PR #1 behaviour). */
    float scale = startup_clampf(fminf((float)startup_dw / (float)vid.vw,
                                        (float)startup_dh / (float)vid.vh),
                                  0.0f, 1e9f);
    float dw = (float)vid.vw * scale, dh = (float)vid.vh * scale;
    float x = (float)(startup_dw - dw) * 0.5f, y = (float)(startup_dh - dh) * 0.5f;
    vid.start_ms = startup_now_ms();
    int quit = 0, skip = 0, skip_held = 0, eos = 0;
    while (!quit && !skip && !eos) {
        for (int i = 0; i < 4; i++)
            if (!startup_video_feed(&vid))
                break;
        startup_video_drain_audio(&vid);
        int frame_eos = 0;
        int64_t pts = startup_video_drain_frame(&vid, &frame_eos);
        if (frame_eos)
            eos = 1;
        if (pts >= 0) {
            /* Pace by the frame's presentation time so the video runs at
             * real speed (and stays near the audio). A frame already past
             * its time is shown at once (catch up). */
            uint64_t target = vid.start_ms + (uint64_t)(pts / 1000);
            uint64_t now = startup_now_ms();
            if (target > now)
                SDL_Delay((uint32_t)(target - now));
        } else {
            SDL_Delay(8);   /* no frame ready yet; wait for the decoder */
        }
        quit = startup_pump_events(&skip, &skip_held);
        if (vid.tex) {
            glViewport(0, 0, startup_dw, startup_dh);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            startup_draw_texture(vid.tex, x, y, dw, dh, 1.0f);
            startup_draw_skip(skip_held);
            platform_swap();
        }
        /* Safety: if the video has run past its own duration, stop. */
        if (vid.duration_us > 0 &&
            startup_now_ms() - vid.start_ms > (uint64_t)(vid.duration_us / 1000) + 2000)
            eos = 1;
        /* And if the decoder produced no frame at all in 10 s, it is
         * broken — give up on the video rather than sit on black. */
        if (!vid.tex && startup_now_ms() - vid.start_ms > 10000)
            eos = 1;
    }
    startup_video_close(&vid);
    return quit;
}

/* ---- entry ---------------------------------------------------------------- */

void android_startup_run(void)
{
    if (startup_done)
        return;
    startup_done = 1;
    platform_get_drawable_size(&startup_dw, &startup_dh);
    if (startup_dw <= 0 || startup_dh <= 0) {
        startup_dw = 640;
        startup_dh = 480;
    }
    platform_gl_init();   /* make the context current on this thread */
    int quit = startup_run_splash();
    if (!quit)
        quit = startup_run_video();
    (void)quit;   /* if the app is closing, the game sees the quit event too */
    /* Clear to black so the first game frame does not show a leftover. */
    glViewport(0, 0, startup_dw, startup_dh);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    platform_swap();
    bk_invalidate_state();   /* the startup's raw GL calls bypassed the backend caches */
    platform_gl_release();   /* hand the context to the render thread */
}

#endif /* __ANDROID__ */
