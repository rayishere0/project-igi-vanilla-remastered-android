# Project IGI - Android Port

## Prerequisites
- Android Studio / JDK 17
- Android SDK, NDK 27.1.12297006, CMake 3.22.1
- SDL2 2.30.10 and gl4es in `deps/android/` (run section 8.1 fetch)

## Building
1. Ensure `deps/android/SDL2` and `deps/android/gl4es` are present.
2. Set `igiExe` in `gradle.properties` pointing to your retail `IGI.exe`.
3. Open `platform/android` in Android Studio or run `gradlew.bat assembleDebug`.
