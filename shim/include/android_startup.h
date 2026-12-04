/* Android startup sequence: splash screen + intro video, both skippable.
 * Runs once, the first time the game sets the video mode, before the main
 * menu. Ray, 2026-12-05. See shim/src/android_startup.c for the details. */
#ifndef IGI_ANDROID_STARTUP_H
#define IGI_ANDROID_STARTUP_H

/* Run the startup sequence (splash -> intro video -> return). No-op after
 * the first call. Safe to call only after the window and GL context exist
 * (platform_set_video_mode, first video-mode set). */
void android_startup_run(void);

#endif
