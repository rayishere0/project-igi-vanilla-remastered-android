# IGI 1 Vanilla Remastered — Test Pack (10-person team)

For the Phase 1 Android build. Each tester fills in their device info once,
runs the checklist on the build, and reports bugs with the template below.
A pass only counts if you saw it on your own phone.

## 1. Your device (fill in once)

- Name:
- Phone model:
- Chip / GPU (e.g. Snapdragon 6s Gen 4 / Adreno 710):
- Android version:
- RAM:
- Screen resolution:

## 2. Test checklist

Mark each Pass / Fail / Not tested. If it fails, file a bug report (section 3).

| # | Test | What to do | Pass / Fail |
|---|------|-----------|-------------|
| 1 | Install | Install the APK. It installs with no error. | |
| 2 | Game data | Copy your own `pc/` folder + the 4 `.AFP` files to the app storage dir. The game finds them (no "data not found"). | |
| 3 | Launch | Open the app. Loading screen appears, then the main menu. If it exits immediately, grab the log (section 3). | |
| 4 | Menu | Menu is visible and navigable. Tap an item (touch) and try a Bluetooth keyboard (arrows + Enter). Both must move the cursor and select. | |
| 5 | Mission load | Start mission 1. It loads and the gameplay HUD appears. Note if it feels smooth or choppy. | |
| 6 | Look / move | Drag on the touchscreen to look (view follows your finger; no jump when a second finger touches). Bluetooth controller: right stick looks, left stick moves. Bluetooth keyboard: WASD/arrows move. | |
| 7 | Fire / actions | Controller fire button fires. Keyboard fire key fires. (Touch fire is Phase 2 — there is no on-screen fire button in Phase 1, so do not report it as missing.) | |
| 8 | Background / resume | Press Home (or lock the phone), then return to the game. It resumes where it was, sound back, no black screen, no restart. | |
| 9 | Save | Reach a checkpoint / save, quit to the menu, re-enter the mission. The save must still be there. | |
| 10 | 10-minute play | Play mission 1 for 10 minutes straight. No crash, no freeze, no sudden lag spike. Note if the phone gets hot. | |

If tests 3–6 pass, Phase 1 is proven (the port runs). If test 3 fails, the log
tells us whether it is the storage path, the recompiler output, gl4es, or SDL.

## 3. Bug report template

Copy this for every bug. One bug per report. Do not write "it crashes" with
nothing else — the device info is what makes it fixable.

- Tester:
- Phone model / Chip / GPU / Android version:
- Build (APK date or commit):
- Test number it failed on:
- What you did (steps, in order):
- What you expected:
- What actually happened:
- Log: run `adb logcat -s igi` right after it happens and paste it. Also
  attach `igi.log` from the app storage dir if you can.
- Screenshot / video (if it is visual):

## 4. Results table (one row per tester per build)

| Tester | Phone / GPU | Android | Tests passed (of 10) | Failed tests | Notes |
|--------|-------------|---------|----------------------|--------------|-------|
| | | | | | |
| | | | | | |

## Notes for the team

- Use your OWN copy of the game data (`IGI.exe` / `pc/` / `.AFP` files).
  Never share game files with each other.
- Cutscenes are skipped in Phase 1 (no FFmpeg for Android yet) — do not
  report that as a bug.
- There are no on-screen touch buttons in Phase 1 — that is Phase 2, and
  they will be drawn by the game itself, not an overlay.
- Report in the group with the test number and your phone model in the
  first line, so the same bug on two phones is easy to spot.
