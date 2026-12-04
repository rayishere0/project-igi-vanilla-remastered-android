# IGI 1 on Android — ANDROID_PLAN.md

Static recompilation of Project I.G.I.: I'm Going In (Innerloop, 2000) as a
full native Android binary, from HenryKun55/igi-recomp (static recomp x86 →
C, MIT). The game already runs natively and fully playable on macOS and PS
Vita; this document is the Android port (Phase 1: get it running).

**Status: NOT compile-checked.** There is no Android SDK and no IGI.exe on
the machine this was written on. Nothing here is proven to build or run
until Ray builds it and tests it on his phone. The device test (section 11)
is the real check.

**What is blocked (read this first).** Two pieces of this port are NOT in
the repo yet, and are NOT delivered here:
- The Gradle project (`platform/android/` — build.gradle, settings.gradle,
  gradle.properties, AndroidManifest.xml). The work to create those files
  was delegated and then removed by a safety flag, and the instruction was
  not to redo it. Section 8.4 gives the complete spec for the Gradle
  project (every file, every key setting) so it can be created as one
  bounded piece of work.
- The dependency fetch script (`tools/fetch_android_deps.py`). Same story.
  Section 8.1 gives the manual fetch steps (download two tarballs,
  extract to `deps/android/`) so the port is buildable without it.

Everything else in this plan — the native platform code, the GLES backend
wiring, the input translation, the storage layout, the CMake Android
branch — IS in the repo. The native `.so` can be built and verified
(section 8.3) without the Gradle project; the APK packaging needs it.

---

## 1. How it works

The repo has three layers, and the Android port only touches the outer one:

1. **`tools/recomp/` (host, build time).** A Python + Capstone recompiler
   that disassembles the user's own `IGI.exe` and translates every function
   to C. It runs on the HOST (Ray's Windows machine) at CMake configure
   time. It never runs on the phone. It needs the exact retail `IGI.exe`
   (1,384,448 bytes, SHA-1 `e4daed6ab0feb7ca5614a0d61fa8aa6c14bd8164`).
   The generated C is compiled by the Android NDK for arm64-v8a.
2. **`runtime/` (the game).** Loads `IGI.exe` into a flat 32-bit guest
   memory image, wires its imports to host thunks, and runs the generated
   code with an exact x87 model. Hand-decompiled hot spots live in
   `runtime/src/native_*.c`. Unchanged by the Android port, except for the
   small Android branches in `main.c` (storage path, logcat, settings).
3. **`shim/` (Windows, reimplemented).** kernel32/user32, DirectDraw /
   Direct3D 7, DirectSound, DirectInput, AVI video, files. The Android
   port is a new platform backend for this layer, plus a fixed-function GL
   provider (gl4es) for the renderer.

The game data is NEVER in the repo. The user supplies their own copy
(section 6).

## 2. Platform decision: SDL2 on Android (not ANativeActivity)

**Decision: reuse SDL2 via its Android port, adapting the desktop SDL
platform layer.** The alternative (pure-NDK `ANativeActivity`, no SDL) was
considered and rejected, for concrete reasons found by reading the code:

- `shim/src/dsound.c` is entirely SDL audio (`SDL_OpenAudioDevice`,
  `SDL_PauseAudioDevice`, `SDL_LockAudioDevice`, a software mixer on the
  SDL callback). SDL2 on Android gives audio for free (OpenSL ES / AAudio
  underneath). ANativeActivity would require rewriting the audio device
  layer with AAudio — a risky change to a working audio path.
- `shim/src/platform_common.c` includes `<SDL.h>` and uses SDL types
  (`Uint32`). `platform_sdl.c` is the desktop implementation. SDL2 on
  Android keeps all of that working unchanged, and the key tables are
  shared (section 7).
- SDL2's Android port handles the hard parts and is battle-tested: the EGL
  context, the activity lifecycle (background/foreground), hardware
  keyboard, game controllers (`SDL_GameController`), touch
  (`SDL_FINGER*`), and Bluetooth/USB mice.
- The Vita proves the pattern in this exact codebase: SDL for audio +
  timer, native APIs for the rest (`platform_vita.c` calls `SDL_Init`
  with only `SDL_INIT_AUDIO | SDL_INIT_TIMER`).

What SDL2 on Android needs that the desktop does not: the Java activity
(`SDLActivity`, from SDL2's `android-project`), and the native code built
as a shared library named `main` (`libmain.so`, which SDLActivity loads
after `libSDL2.so`). Both are handled by the Gradle project (section 8.4)
and the CMake Android branch (section 7). The entry point is `SDL_main`
(`main.c` includes `<SDL_main.h>` on Android, so `main()` becomes
`SDL_main`).

## 3. Rendering: gl4es (desktop GL on top of OpenGL ES)

**The problem.** `shim/src/render_gl.c` (the D3D7 front end) and
`shim/src/render_backend.c` (the GL backend) use fixed-function desktop
OpenGL: `glBegin`/`glEnd`, `glMatrixMode`, `glLightfv`, `glMaterialfv`,
`glTexEnvi`/`glTexEnvfv` with `GL_COMBINE`, `glFog*`, client-state vertex
arrays (`glVertexPointer`/`glColorPointer`/…), `glPolygonMode`,
`glFogCoordPointer`. OpenGL ES 2/3 has **no** fixed-function pipeline, so
the backend cannot run on raw GLES.

**The solution: gl4es** (ptitSeb/gl4es, MIT, pinned commit
`8b1a3da5d2331d0f88b70be25963182d46eed857`, 2026-11-11). gl4es implements
desktop GL — including the full fixed-function pipeline — on top of
OpenGL ES, by generating shaders under the hood. It is the Android
equivalent of vitaGL on the Vita: the Vita runs this exact renderer
through vitaGL (FFP over GXM), and Android runs it through gl4es (FFP
over GLES). `render_gl.c` and `render_backend.c` are **unchanged** except
for the GL header selection (an `#elif defined(__ANDROID__)` branch that
includes gl4es's `GL/gl.h`).

Why not rewrite the backend to GLES shaders? That is the "proper" fix,
but it is a 1,500+ line rewrite of the backend plus front-end changes,
and it risks visual differences (the FFP lighting, texture combiners and
fog would all have to be reimplemented exactly in shaders). gl4es lets
the proven renderer run unchanged, exactly like vitaGL does on the Vita.
A native GLES shader backend is a possible later optimisation, not
Phase 1.

**Details that matter.**
- gl4es is built from source as a CMake subdirectory (`add_subdirectory`
  in the CMake Android branch). Its CMake target is `GL` (libGL.so) and
  its header is `include/GL/gl.h`. Its CMake has an `ANDROID` option
  (on automatically under the NDK toolchain) which sets `-DANDROID
  -DNOX11 -DNO_GBM -DDEFAULT_ES=2` — GLES 2 is the backend.
- The SDL platform requests a GLES 2.0 context
  (`SDL_GL_CONTEXT_PROFILE_ES`, major 2, minor 0, depth 24,
  double-buffered). gl4es initialises on the first GL call, which happens
  after `platform_gl_init` makes the context current on the render thread
  — the context must be current before the first GL call (verify on
  device if the first frame is black).
- The Vita-only GPU arena (`vglForceAlloc` / `vglGetFrameNumber` in
  `render_gl.c`) is already `#if defined(__vita__)`-guarded, so Android
  uses the desktop client-array / heap path, which gl4es supports (client
  vertex arrays are valid in GLES 2.0 when no VBO is bound, and gl4es
  translates them).
- The render thread (`render_queue.c`, pthreads) is unchanged; on Android
  it calls `platform_gl_init` (`SDL_GL_MakeCurrent`) to take the context,
  like the desktop build. The thread is on by default; `render_thread=0`
  in `igi.cfg` turns it off.
- **Main risk (honest):** gl4es is the least-proven piece. If gl4es is
  missing a GL function the backend uses, or has a bug with a specific
  texture combiner, rendering breaks. The mitigation is the device test
  (section 11) — a wrong or black frame points at gl4es first — and the
  fallback is a native GLES shader backend (a larger Phase 2 effort).

## 4. Input (Phase 1)

No visible on-screen controls in Phase 1. The game is controlled by a
Bluetooth / USB keyboard, a Bluetooth / USB game controller, the
touchscreen (drag/tap, no visible buttons), or a Bluetooth / USB mouse.
The visible on-screen controls are Phase 2 (section 9), drawn by the
game's own HUD, in-UI — never an Android overlay.

All input feeds the same three APIs (`shim/include/pad_input.h`,
`shim/src/platform_common.c`), so the game's own bindings apply:

- **Keyboard (BT/USB).** `SDL_KEYDOWN`/`SDL_KEYUP` from SDL2 on Android
  (SDL maps Android key events to SDL scancodes for a hardware keyboard).
  Mapped by the shared tables `platform_sdl_to_dik` /
  `platform_sdl_to_vk` (moved from `platform_sdl.c` into
  `platform_common.c` so desktop and Android share one copy) into the
  DirectInput state, the key-event buffer, and the Win32 key messages the
  menus read. Identical to the desktop build.
- **Game controller (BT/USB, `SDL_GameController`).** Buttons map to the
  pad controls the Vita uses (A→Cross, B→Circle, X→Square, Y→Triangle,
  LB→L, RB→R, Back→Select, Start→Start, D-pad→D-pad, stick clicks→L3/R3)
  via `pad_control()`, so Options → Controls bindings apply unchanged.
  Left stick → the four movement directions (OR'd with the touch virtual
  stick; `pad_control` is not reference-counted, so the two sources share
  one press per direction, like the Vita). Right stick → relative mouse
  look, scaled by elapsed time (9 counts/s per unit, ×
  `stick_sensitivity` from `igi.cfg`, like the Vita's `look_speed`).
- **Touchscreen.** Modelled on the Vita's `front_touch`
  (`shim/src/platform_vita.c`), driven by SDL finger events
  (`SDL_FINGERDOWN`/`SDL_FINGERMOTION`/`SDL_FINGERUP`, normalised
  coordinates scaled to drawable pixels). Touch positions are mapped to
  game pixels through the renderer's viewport (`render_backend_viewport`,
  so letterboxing is honoured — a tap lands where the finger is, not
  offset by the black bars).
  - Menus / map computer: the first finger only. The cursor is snapped to
    the touch point once, then follows real movement; a short, still
    touch clicks on release. No click while the controls screen waits for
    a key (it would bind the mouse button).
  - Gameplay: a drag aims (relative mouse look; the finger that drives the
    view keeps it, so adding a second finger never jumps the view).
    `touch_mode=split` in `igi.cfg` makes the left half a virtual
    movement stick (anchored where it landed, ~40% deflection threshold)
    and the right half the aim pad. Both halves work at once
    (multi-touch).
  - Aim scale is computed from the drawable width (a full-width drag is
    ~960 mouse counts, the Vita's feel), so it is the same on any screen.
- **Mouse (BT/USB).** `SDL_MOUSEMOTION`/`SDL_MOUSEBUTTONDOWN`/`UP`/
  `SDL_MOUSEWHEEL`, like the desktop build (relative motion, buttons,
  wheel), mapped through the viewport-aware `to_game()`.

**Suspend / resume** mirrors the Vita: on
`SDL_APP_WILLENTERBACKGROUND` the audio is paused and the game loop parks
at the input checkpoint (no new GPU work while backgrounded); on
`SDL_APP_DIDENTERFOREGROUND` it resumes where it was. No process exit,
no context recreation.

## 5. Audio, video, files

- **Audio:** unchanged. `shim/src/dsound.c` is SDL audio (software mixer
  on the SDL callback, 44.1 kHz stereo float). SDL2 on Android drives it
  via OpenSL ES / AAudio. No code change.
- **Cutscene video:** skipped in Phase 1. The desktop build plays Indeo 5
  AVI cutscenes through libavcodec when available; building FFmpeg for
  Android is not part of Phase 1, so the game skips the cutscenes (the
  same behaviour as the desktop build without libavcodec). The game
  continues past them.
- **Files:** the Win32 file shims (`shim/src/kernel32.c`) map Windows
  paths onto the game directory (`g_game_dir`). The CD check reads the
  `.AFP` files from the parent of the `pc/` directory (`g_cd_dir` =
  `g_game_dir` + `/..`), so the `.AFP` files sit next to `pc/`, not
  inside it (section 6).

## 6. Storage + first-run flow

**Layout (mirrors the Vita: `ux0:data/igi/` → the app's external files
dir).** The app uses the app-specific external files dir
(`SDL_AndroidGetExternalStoragePath()`), which needs **no storage
permission** on Android 10+:

```
<external-files>/                          <- SDL_AndroidGetExternalStoragePath()
    ANYS.AFP                               <- from the CD root
    CONFIG.AFP
    MPZM.AFP
    YMBE.AFP
    igi.cfg                                <- optional, key=value (see below)
    igi.log                                <- the game's log (also logcat, tag "igi")
    pc/
        IGI.exe                            <- the whole pc/ folder from the CD (~480 MB)
        missions/...
        language/...
        menusystem/...
        config.qvm                         <- the player's bindings (written by the game)
```

On Ray's phone this is `/storage/emulated/0/Android/data/com.igi.recomp/files/`
(reachable over USB / a file manager). The game directory the code uses
is `<external-files>/pc` (`g_game_dir`).

**First run.** `main.c` (Android branch) initialises SDL minimally,
resolves the storage path, and sets the game dir to `<external>/pc`. If
`pc/IGI.exe` is missing, the game cannot load and it logs the exact path
it looked for (logcat tag `igi`, and `igi.log` if it could be opened) —
that path is what the user must copy the files to. There is no in-app
file picker in Phase 1; the user copies the files with a PC / file
manager, the same as the Vita (VitaShell).

**`igi.cfg`** (optional, `<external-files>/igi.cfg`, one `key=value` per
line, `#` comments). The Android settings it owns (Phase 1):

```
touch_mode=drag          # drag (a drag anywhere aims) or split (left half = virtual stick, right half = aim)
stick_sensitivity=1.0    # touch / right-stick look multiplier (0.25 - 4.0)
front_touch=1            # 0 turns the touchscreen off
onscreen_buttons=1       # 0 turns the on-screen buttons off (default 1, on)
aspect=keep              # keep (default) = 4:3 with black side bars; fill = stretch to the wide display
native=1                 # 1 = hand-decompiled game functions on (default); 0 = recompiled code only; -FN = all but FN
terrain_exact=0          # 1 = bit-exact terrain (double precision); 0 = fast (single precision)
render_thread=1          # 0 turns the render thread off
```

## 7. Files added / changed

**Added:**

| File | What it is |
|---|---|
| `shim/src/platform_android.c` | Android platform (SDL2): window, GLES 2.0 context, events, keyboard / controller / touch / mouse input, suspend/resume. Guarded by `#if defined(__ANDROID__)`. |
| `shim/include/android_settings.h` | Android settings API + storage-path helper. |
| `shim/src/android_settings.c` | `igi.cfg` reader (same key=value file as the Vita) + `android_storage_path()` (cached `SDL_AndroidGetExternalStoragePath()`). Guarded by `#if defined(__ANDROID__)`. |
| `ANDROID_PLAN.md` | This file. |

**Changed:**

| File | Change |
|---|---|
| `CMakeLists.txt` | Android branch: validates SDL2 + gl4es in `deps/android/`, builds the game as a shared library named `main` (`libmain.so`), links `SDL2::SDL2`, `GL` (gl4es), `GLESv3`, `EGL`, `android`, `log`, `m`. `IGI_TARGET` variable (`main` on Android, `igi` elsewhere). macOS/Vita branches untouched. |
| `runtime/src/main.c` | Android: includes `<SDL.h>` + `<SDL_main.h>` (so `main()` becomes `SDL_main`), game dir defaults to `<external>/pc`, log to `<external>/igi.log`, `rt_log` also writes to logcat (tag `igi`), `android_settings_init()` after the game dir is set, `native` / `terrain_exact` read from `igi.cfg` (mirroring the Vita branches). |
| `shim/src/platform_sdl.c` | Guard now `#if !defined(__vita__) && !defined(__ANDROID__)` (Android has its own platform file). The `sdl_to_dik` / `sdl_to_vk` tables moved to `platform_common.c` (shared); call sites now use `platform_sdl_to_dik` / `platform_sdl_to_vk`. Desktop behaviour unchanged. |
| `shim/src/platform_common.c` | The SDL scancode tables, as shared `platform_sdl_to_dik()` / `platform_sdl_to_vk()` (one copy for desktop + Android). |
| `shim/include/platform.h` | Declarations for the shared key tables. |
| `shim/src/render_gl.c` | GL header: `#elif defined(__ANDROID__)` includes gl4es's `GL/gl.h`. |
| `shim/src/render_backend.c` | Same GL header branch. New `render_backend_viewport()` (the game image's placement in the drawable, for touch/mouse mapping). |
| `shim/include/render_backend.h` | Declaration for `render_backend_viewport()`. |
| `shim/src/render_queue.c` | GL header: `#elif defined(__ANDROID__)` includes gl4es's `GL/gl.h` (+ pthread/semaphore). `want_thread()` reads `render_thread=` from `igi.cfg` on Android (mirroring the Vita branch). |
| `.gitignore` | Android build outputs (`platform/android/build/`, `.gradle/`, `local.properties`, `*.apk`). |

**Not changed (deliberately):** `render_gl.c` and `render_backend.c`
rendering logic, `runtime/src/native_*.c`, `shim/src/dsound.c`,
`shim/src/dinput.c`, `shim/src/pad_input.c`, `runtime/src/igi_controls.c`,
`runtime/src/igi_menu_patch.c`, `runtime/src/vita_menu.c`, the recompiler
(`tools/recomp/`), `tools/qvm/`, `tools/res/`, and every Vita file. The
macOS and Vita builds must keep working; the Android code is additive and
guarded by `#if defined(__ANDROID__)`.

## 8. Build steps

### 8.0 Prerequisites (Ray's machine, Windows)

- The repo (this one), with the Android changes in it.
- Your own retail `IGI.exe` (1,384,448 bytes, SHA-1
  `e4daed6ab0feb7ca5614a0d61fa8aa6c14bd8164`) + the full `pc/` folder
  from the CD, and the four `.AFP` files from the CD root. Never in the
  repo.
- Python 3 with `capstone` (`pip install capstone`) — the recompiler.
- Android Studio (JDK 17) with: AGP 8.10.1, Gradle 8.11.1, NDK
  27.1.12297006, CMake 3.22.1, compileSdk 35, minSdk 28, targetSdk 35.
  (The same toolchain Ray already uses for his other Android projects.)
- Internet once, to fetch SDL2 + gl4es (section 8.1).

### 8.1 Fetch SDL2 + gl4es (by hand — no fetch script exists)

There is no automated fetch script in the repo. Fetch them by hand into
`deps/android/` (which is git-ignored, so they never enter the repo):

1. **SDL2 2.30.10.**
   Download `https://github.com/libsdl-org/SDL/releases/download/release-2.30.10/SDL2-2.30.10.tar.gz`.
   Extract it so the result is `deps/android/SDL2/` (strip the top-level
   `SDL2-2.30.10/` directory). Verify it contains `CMakeLists.txt` and
   `android-project/app/src/main/java/org/libsdl/app/SDLActivity.java`.
2. **gl4es, pinned commit `8b1a3da5d2331d0f88b70be25963182d46eed857`.**
   Download `https://github.com/ptitSeb/gl4es/archive/8b1a3da5d2331d0f88b70be25963182d46eed857.tar.gz`.
   Extract it so the result is `deps/android/gl4es/` (strip the top-level
   `gl4es-8b1a3da5…/` directory). Verify it contains `CMakeLists.txt`,
   `include/GL/gl.h`, and `src/CMakeLists.txt`.

If either is missing or wrong, the CMake configure step fails with a
message naming the exact path and URL (section 7, `CMakeLists.txt`).

### 8.2 Put the game files where the build expects them

The recompiler runs at CMake configure time from the user's own
`IGI.exe`. Either place it at `gamedata/pc/IGI.exe` in the repo checkout
(`gamedata/` is git-ignored) or pass `-DIGI_EXE=C:/path/to/IGI.exe` to
CMake (the Gradle project passes it through from the `igiExe` property,
section 8.4). The whole `pc/` folder is only needed on the phone, not
for the build — but the recompiler reads `IGI.exe` itself, so that one
file must be present at configure time.

### 8.3 Build the native libraries (verifiable without the Gradle project)

This proves the native code compiles and links, before the APK exists:

```bat
cd <repo>
cmake -S . -B build-android -G Ninja ^
  -DCMAKE_TOOLCHAIN_FILE=%LOCALAPPDATA%\Android\Sdk\ndk\27.1.12297006\build\cmake\android.toolchain.cmake ^
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 ^
  -DIGI_EXE=C:\path\to\IGI.exe
cmake --build build-android
```

Expected outputs in `build-android/`: `libmain.so` (the game),
`libSDL2.so`, `libGL.so` (gl4es). If CMake fails, it is either a missing
`IGI.exe` (it names the path), missing SDL2/gl4es (it names the path and
URL), or a real compile error — paste it back. **This step is the
critical gate: if the `.so` files build, the native port is real; the APK
is packaging.**

### 8.4 The Gradle project (spec — the files are NOT in the repo yet)

The Gradle project lives at `platform/android/` and is **not yet in the
repo** (see the note at the top). It must be created from this spec as
one bounded piece of work. The spec:

- `platform/android/settings.gradle`: `rootProject.name = 'igi-android'`,
  `include ':app'`; pluginManagement + dependencyResolutionManagement
  with `google()`, `mavenCentral()`, `gradlePluginPortal()`.
- `platform/android/build.gradle` (app module, **Groovy DSL only**):
  `id 'com.android.application' version '8.10.1'`; `namespace` +
  `applicationId 'com.igi.recomp'`; `compileSdk 35`, `minSdk 28`,
  `targetSdk 35`; `defaultConfig { versionCode 1, versionName "0.5.0",
  ndk { abiFilters 'arm64-v8a' } }`; `externalNativeBuild { cmake {
  path '../../../CMakeLists.txt', version '3.22.1', arguments
  '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-28', and
  '-DIGI_EXE=<value of the igiExe property if set>' } }`; `buildTypes {
  release { minifyEnabled false } }`; `compileOptions` Java 17;
  `sourceSets { main { java { srcDirs = ['src/main/java',
  '../../deps/android/SDL2/android-project/app/src/main/java'] } } }`
  (the second dir is SDL2's Java, including `SDLActivity`); fail the
  build with a clear message if the SDL2 Java dir does not exist yet
  ("run the section 8.1 fetch first").
- `platform/android/gradle.properties`: `org.gradle.jvmargs=-Xmx2048m`,
  `android.useAndroidX=true`, and a commented-out
  `igiExe=C:/path/to/IGI.exe` the user sets.
- `platform/android/gradle/wrapper/gradle-wrapper.properties`:
  Gradle 8.11.1 distribution.
- `platform/android/app/src/main/AndroidManifest.xml`: package
  `com.igi.recomp`; `android:label "Project IGI"`;
  `android:theme "@android:style/Theme.NoTitleBar.Fullscreen"`; activity
  `org.libsdl.app.SDLActivity` as the LAUNCHER (`MAIN` + `LAUNCHER`),
  `android:configChanges="keyboard|keyboardHidden|orientation|screenSize|screenLayout|uiMode"`,
  `android:screenOrientation="sensorLandscape"`, `android:exported="true"`.
  **No permissions** (the app-specific external storage needs none).
- `platform/android/README.md`: open `platform/android` in Android
  Studio (JDK 17), fetch the deps first (section 8.1), set `igiExe` in
  `gradle.properties`, sync, build.

Then build the APK: in Android Studio, Build → Build APK(s), or
`gradlew.bat assembleDebug` from `platform/android/`. The APK is at
`platform/android/app/build/outputs/apk/debug/app-debug.apk`.

### 8.5 Install + first run

```bat
adb install -r platform\android\app\build\outputs\apk\debug\app-debug.apk
```

Then copy the game data to the phone (USB / file manager) so it ends up
at `/storage/emulated/0/Android/data/com.igi.recomp/files/` with the
layout in section 6 (the four `.AFP` files at the root, the whole `pc/`
folder under it). Then launch the app. If it shows nothing / exits,
read the log first (`adb logcat -s igi`) — it names the path it looked
for.

## 9. What is NOT done (Phase 2)

Phase 1 is "get it running". These are explicitly out of scope and are
Phase 2 (or later). Do not present any of them as done.

- **In-UI enhancements** (the point of this port, but Phase 2):
  - Menu edits via `tools/qvm/qvm.py` (decode the `.qvm` menu scripts,
    change them, re-encode) and the C mirror in
    `runtime/src/igi_menu_patch.c` (which already adds the Vita options
    screen the same way — the Android screen follows that pattern, e.g.
    an "Android" options screen with the touch / sensitivity / display
    rows, registered through the same script-function dictionary as
    `vita_menu.c`).
  - Asset swaps via `tools/res/resfile.py` (repack the `.res` archives:
    UI textures, fonts).
  - Native-C HUD patches (`runtime/src/native_*.c`) for HUD behaviour
    (crosshair, objective display, FPS), drawn by the game itself.
- **On-screen touch controls — DONE (2026-12-05).** The fixed design
  (Ray, 2026-12-04) is implemented, 1:1 with the reference image
  (`workspace/user/media_library/image/image-18d6a48c.png` — IGI 1
  running on a phone in a snowy mission). The controls are drawn by the
  game's own HUD (in-UI), never an Android overlay, and they look
  **1:1 like the reference image**. The exact spec:
  - **NOTHING fancy. Subtle white only. No extra padding, no heavy
    backgrounds, no glass, no glow. Plain and simple.**
  - **Top-left:** a small hamburger/menu icon (thin white outline).
  - **Top-right:** plain white `Map` text label (no icon, no background).
  - **Left side:** a small white circular joystick (just a plain white
    circle) plus a small stance figure icon.
  - **Right side:** a large circular fire button with a bullet icon, a
    crosshair/aim button, a running-man (sprint) icon, and a small
    bottom-right cluster (jump, reload, use, next weapon).
  - **All of them:** thin white outlines, semi-transparent, minimal,
    floating directly over the game view. No panels, no filled
    backgrounds, no padding around them.
  - **Do NOT use the Vita's button look** (semi-transparent rounded
    rects with a one-letter label, drawn by `bk_buttons`) — the Android
    controls use this reference style instead. Do not invent a different
    control style.
  - Implementation: the renderer has the `bk_buttons` / `ButtonsCmd`
    path (used by the Vita); the Android buttons reuse it with a new
    style 1 (thin white circle outlines + line-drawn icons, plain white
    text, no fill). The platform layer (`shim/src/platform_android.c`,
    "on-screen touch buttons + Skip") builds the layout from one table
    of drawable fractions, submits it once per presented frame, and
    hit-tests the same rects. The buttons press the same pad controls
    the pad uses, so Options → Controls bindings apply — and they only
    work because the Android build adds the pad keys as extra bindings
    (`runtime/src/igi_controls.c` `ensure_pad_bindings`); without that
    the pad scheme is off on Android and the buttons would do nothing.
    `onscreen_buttons=1` in `igi.cfg` is the default (on); `=0` turns
    them off. When the buttons are on, the joystick replaces the SPLIT
    left-half stick and any finger not on a button aims (drag-to-look).
  - **Skip button — DONE (2026-12-05).** A small `Skip` button,
    top-right, the same subtle-white style (thin outline pill, plain
    white text), visible ONLY during an in-engine cutscene (never in
    normal gameplay — top-right is the `Map` text then). Tapping it
    presses Escape, which is the PC skip key for the in-engine
    cutscenes (mission 1/2 ANYA fly-over briefing etc.). It shares the
    top-right spot with `Map` but they never show at the same time.
    The same button/system is reused on the startup splash and intro
    video (section 13).
- **Startup sequence (splash + intro video) — DONE (2026-12-05).**
  See section 13. The app shows Ray's AKASH RAY `</>` DEVELOPER logo
  (fades in, holds, fades out), then plays the Project IGI intro video,
  then the main menu. Both are skippable with the same Skip button.
- **FFmpeg cutscenes on Android** (Indeo 5 AVI). Needs FFmpeg built for
  Android. The in-game AVI cutscenes are still skipped (the engine's
  AVI path is not built for Android); the Skip button covers them. The
  intro video at startup is a separate path (MediaCodec, section 13),
  not the engine's AVI path.
- **A settings screen for the Android options** (touch mode,
  sensitivity, display). The `igi.cfg` file is the Phase 1 interface;
  the in-game screen is Phase 2 (the Vita menu pattern).

## 10. Known limits (Phase 1, honest)

- **Not compile-checked.** No Android SDK and no `IGI.exe` on the
  machine this was written on. The build may fail; the failures that
  matter are the ones Ray hits (section 8.3 names the likely ones).
- **Cutscenes are skipped** (no FFmpeg for Android in Phase 1).
- **No visible touch controls** in Phase 1 (they are Phase 2). The game
  is controlled by a Bluetooth / USB keyboard, a Bluetooth / USB game
  controller, the touchscreen (drag to aim, tap to click), or a Bluetooth
  / USB mouse.
- **The render thread + EGL context across suspend/resume** is SDL's
  job; the game parks its loop while backgrounded, but whether the GL
  context and all textures survive a background/foreground cycle on a
  given phone is unproven until tested.
- **gl4es is the main technical risk** (section 3). If the first frame
  is black or wrong, gl4es is the first suspect.
- **The game renders at the resolution the game requests** (640x480,
  800x600, 1024x768…); the renderer letterboxes it into the phone screen.
  There is no dynamic-resolution or sub-native scaling in Phase 1.
- **The `igi.cfg` file is hand-edited** in Phase 1 (no in-game editor).
- **App lock / permissions:** none. The app uses only its own
  app-specific external storage, so it needs no storage permission.
- **The destination repo** is
  `https://github.com/rayishere0/project-igi-vanilla-remastered-android`
  (Ray created it, public, empty). Push the Android changes there
  (`master` → `main`) once Phase 1 is verified. Never push to
  HenryKun55's repo.
- **The OpenIGI-based IGI 1 Android port stays the working fallback**
  while this proves itself. Do not replace it until this port is
  confirmed playable on device.

## 11. Device test checklist (what Ray must test to prove Phase 1)

Build it (section 8), install it, copy the game data (section 6), then
prove each of these on the phone. Report back with what happened for
each — a pass is only a pass if it is seen on the device.

1. **Build:** the CMake step (section 8.3) produces `libmain.so`,
   `libSDL2.so`, `libGL.so` with no errors. (If it fails, paste the
   error.)
2. **Launch:** the app opens and the game loads (loading screen, then
   the main menu). If it exits immediately, send `adb logcat -s igi`
   from the launch.
3. **Menu:** the main menu is visible and navigable. Tap an item (touch
   tap-to-click) and use a Bluetooth keyboard (arrows + Enter) — both
   must move the cursor and select.
4. **Mission load:** start mission 1 (or any mission). It loads and the
   gameplay HUD appears. Note the frame rate feel (smooth / choppy).
5. **Look / move:** drag on the touchscreen to look (the view must
   follow the finger, no jump when a second finger touches); a Bluetooth
   controller's right stick looks and left stick moves; a Bluetooth
   keyboard's WASD/arrows move and the mouse (if connected) looks.
6. **Fire / actions:** the controller's fire button fires; the keyboard's
   fire key fires. The on-screen fire button fires, the joystick moves,
   aim/sprint/jump/stance/reload/use/weapon and the hamburger and Map all
   work (section 9), and the Skip button appears only during a cutscene
   and skips it. A drag anywhere not on a button still aims.
7. **Background / resume:** press Home (or lock the phone), then return
   to the game. It must resume where it was, with sound back, not a
   black screen or a restart.
8. **Save:** reach a checkpoint / save, quit to the menu, re-enter the
   mission — the save must be there (`config.qvm` and the save live
   under the game dir).
9. **Log:** send `adb logcat -s igi` (and `igi.log` from the storage
   dir) for any failure, plus the phone model / Android version / what
   was on screen when it happened.

If 2–5 pass, Phase 1 is proven (the port runs). If 2 fails, the log
names whether it is the storage path, the recompiler output, gl4es, or
SDL.

## 12. Versions pinned

| Piece | Version / commit |
|---|---|
| igi-recomp (upstream) | master `278eaf6394f7f42c7de6cffef2cf982154f59899` |
| SDL2 | 2.30.10 (`SDL2-2.30.10.tar.gz`) |
| gl4es | commit `8b1a3da5d2331d0f88b70be25963182d46eed857` (2026-11-11) |
| AGP / Gradle / NDK / CMake | 8.10.1 / 8.11.1 / 27.1.12297006 / 3.22.1 |
| compileSdk / minSdk / targetSdk | 35 / 28 / 35 |
| JDK | 17 |
| ABI | arm64-v8a only |
| IGI_PORT_VERSION | 0.5.0 |
| Package | `com.igi.recomp` |
| Retail IGI.exe | 1,384,448 bytes, SHA-1 `e4daed6ab0feb7ca5614a0d61fa8aa6c14bd8164` |

## 13. Startup sequence (splash + intro video) — DONE 2026-12-05

Order: app launches → splash → intro video → main menu / game.

- **Splash.** Ray's `AKASH RAY </> DEVELOPER` circular logo
  (`platform/android/app/src/main/assets/splash.png`, 1254×1254, 2.4 MB),
  centred on a black background, preserving its aspect (square), with a
  margin. It fades in (0.8 s), holds (1.2 s), then fades out (0.8 s).
  ~2.8 s total if not skipped. The PNG is decoded at runtime with
  Android's BitmapFactory (JNI) — the tree has no PNG decoder of its
  own — then uploaded as a GL texture and drawn as a quad through
  gl4es.
- **Intro video.** The Project IGI intro cutscene
  (`platform/android/app/src/main/assets/intro.mp4`, H.264 1440×1080
  29 fps + AAC stereo 44.1 kHz, 121 s, **88.7 MB** — see the APK-size
  note below). It plays full-screen, pillarboxed (the video is 4:3,
  like the game — the same framing as Fix 1), on black, before the
  main menu.
- **Skip on both.** The SAME Skip button as the in-game cutscene Skip
  (section 9): top-right, small, subtle white, thin outline pill, plain
  white text — the same button table, the same rect, the same drawing
  (`bk_buttons` style 1) and the same hit-test. Tapping Skip on the
  splash goes straight to the video; tapping Skip on the video goes
  straight to the game. The only difference is that during startup the
  render queue is not running yet, so the button is submitted by
  calling `bk_buttons` directly (after `bk_params`) instead of through
  `render_onscreen_buttons`.

**How the video plays.** The engine's AVI/FFmpeg path is NOT built for
Android (cutscenes are skipped in Phase 1), so the video is decoded
with the Android NDK's MediaCodec (`AMediaExtractor` +
`AMediaCodec`, the native route) into RGBA pixels and drawn as a
regular GL texture through gl4es (the same fixed-function path as the
splash). That keeps everything in the game's own GL context, so the
GL-drawn Skip button overlays the video. A MediaPlayer +
SurfaceTexture would give an external OES texture that gl4es's
fixed-function pipeline cannot sample, and a separate VideoView would
put the video on top of the GL surface, hiding the GL Skip button.
Audio is decoded by the same MediaCodec and played through SDL audio
(`SDL_QueueAudio`). Video frames are paced by their presentation
timestamps (real speed, near the audio); the YUV→RGBA conversion is
software (BT.601). The decoder is assumed to output NV12 (semi-planar)
— what the hardware decoders in these phones report, including when
they report the "flexible" colour format. Linked: `mediandk`
(`CMakeLists.txt`, Android branch).

**Where it runs.** `shim/src/android_startup.c` (+
`shim/include/android_startup.h`), called once from
`platform_set_video_mode` the first time the GL context is created,
before the game shows its menu. It makes the context current on the
game/main thread (`platform_gl_init`), plays, then releases it
(`platform_gl_release`) so the render thread can take it. If the
splash cannot be decoded or the video cannot be opened, that phase is
skipped (logged) and the game starts anyway — a missing video never
blocks the game. The video needs the MP4 stored uncompressed in the
APK (aapt2 does not compress `.mp4` by default); if the build ever
compresses it, the extractor gets no file descriptor and the video is
skipped — add `noCompress 'mp4'` to the app's `build.gradle` in that
case.

**APK-size note.** The intro video is 88.7 MB, so the APK grows by
about that much (plus the 2.4 MB logo). That is the cost of bundling
the video as an app asset, which is what Ray asked for. It is under
GitHub's 100 MB per-file limit, but it is a large file to push.
If the size becomes a problem, the alternative is to ship the video
as game data (next to `pc/`, like the `.AFP` files) instead of as an
APK asset — that is a packaging decision for Ray, not a code change
(the decoder takes a file descriptor, so a file path works too).

**Test.** Launch the app: the logo fades in/out, then the intro plays
with sound, then the main menu. Tap Skip on the splash → the video
starts at once. Tap Skip on the video → the main menu at once. Kill
the app mid-video and relaunch — it must start cleanly (the sequence
runs once per launch).
