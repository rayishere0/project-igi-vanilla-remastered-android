/* Android run-time settings, backed by igi.cfg (see shim/include/android_settings.h).
 *
 * The file lives in the app's external storage, next to the pc/ directory
 * (the same place the Vita keeps it: ux0:data/igi/igi.cfg next to
 * ux0:data/igi/pc). One key=value per line, '#' comments, blank lines
 * ignored. The game reads it at start-up; there is no in-game editor for it
 * in Phase 1 (the Vita menu pattern covers that in Phase 2). */
#if defined(__ANDROID__)
#include "android_settings.h"

#include "runtime.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char s_storage[1024];
static int s_storage_ok;

const char *android_storage_path(void)
{
    if (s_storage_ok)
        return s_storage;
    const char *ext = SDL_AndroidGetExternalStoragePath();
    if (!ext || !*ext)
        return NULL;
    snprintf(s_storage, sizeof(s_storage), "%s", ext);
    s_storage_ok = 1;
    return s_storage;
}

static char s_controls_path[1024 + 32];
static int s_controls_path_ok;

const char *android_controls_path(void)
{
    const char *root = android_storage_path();
    if (!root)
        return NULL;
    if (!s_controls_path_ok) {
        snprintf(s_controls_path, sizeof(s_controls_path), "%s/controls_layout.cfg", root);
        s_controls_path_ok = 1;
    }
    return s_controls_path;
}

static char s_cfg[8192];
static int s_loaded;

void android_settings_init(void)
{
    if (s_loaded)
        return;
    s_loaded = 1;
    const char *root = android_storage_path();
    if (!root)
        return;
    char path[1100];
    snprintf(path, sizeof(path), "%s/igi.cfg", root);
    FILE *f = fopen(path, "r");
    if (!f) {
        rt_log("android: no igi.cfg at %s (defaults apply)", path);
        return;
    }
    size_t n = fread(s_cfg, 1, sizeof(s_cfg) - 1, f);
    s_cfg[n] = 0;
    fclose(f);
    rt_log("android: read igi.cfg (%u bytes)", (unsigned)n);
}

/* Value of `key` in the loaded file (the text after "key=" up to the end of
 * the line, with trailing whitespace stripped), or NULL. */
const char *android_cfg_get(const char *key)
{
    if (!s_loaded)
        android_settings_init();
    size_t kn = strlen(key);
    for (const char *p = s_cfg; *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        /* Skip leading whitespace and '#' comments. */
        size_t i = 0;
        while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r'))
            i++;
        if (i < len && p[i] != '#' && len - i > kn && memcmp(p + i, key, kn) == 0 && p[i + kn] == '=') {
            static char val[256];
            size_t vn = len - i - kn - 1;
            if (vn >= sizeof(val))
                vn = sizeof(val) - 1;
            memcpy(val, p + i + kn + 1, vn);
            val[vn] = 0;
            /* Strip trailing whitespace. */
            while (vn > 0 && (val[vn - 1] == ' ' || val[vn - 1] == '\t' || val[vn - 1] == '\r'))
                val[--vn] = 0;
            return val;
        }
        p = eol ? eol + 1 : p + len;
    }
    return NULL;
}

int android_settings_touch_mode(void)
{
    const char *v = android_cfg_get("touch_mode");
    return v && strcmp(v, "split") == 0 ? PAD_TOUCH_SPLIT : PAD_TOUCH_DRAG;
}

float android_settings_stick_sensitivity(void)
{
    const char *v = android_cfg_get("stick_sensitivity");
    if (!v || !*v)
        return 1.0f;
    float f = (float)strtod(v, NULL);
    if (f < 0.25f)
        f = 0.25f;
    if (f > 4.0f)
        f = 4.0f;
    return f;
}

int android_settings_front_touch(void)
{
    const char *v = android_cfg_get("front_touch");
    return !v || v[0] != '0';
}

int android_settings_onscreen_buttons(void)
{
    /* Phase 2: the visible buttons are drawn by the game's own HUD, in-UI.
     * On by default on Android (the touch controls are the point of the
     * port); onscreen_buttons=0 in igi.cfg turns them off. The renderer
     * already has the bk_buttons path for them. */
    const char *v = android_cfg_get("onscreen_buttons");
    return !v || v[0] != '0';
}

int android_settings_aspect_keep(void)
{
    /* True 16:9 widescreen is the default: the game fills the whole phone
     * screen and the renderer widens the horizontal FOV to match, so
     * nothing is stretched and circles stay round. Only an explicit
     * aspect=keep in igi.cfg restores the 4:3 pillarbox (black bars). */
    const char *v = android_cfg_get("aspect");
    return v && strcmp(v, "keep") == 0;
}

#endif
