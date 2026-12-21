# Tumblebugs Native ARM64 Android Port (`tumblebugs-recomp`)

A standalone, touch-first native Android (`arm64-v8a`) port of **Tumblebugs** (Wildfire Studios / GameHouse, 2005) powered by ahead-of-time static x86-to-C11 recompilation of `game.dll` plus custom C++17 Win32 / MSVC EH / OpenGL 1.1 → GLES2 / SEAL audio / Expat XML runtime shims.

> **Note:** No copyrighted game binaries or media files are stored in this repository. Supply your own legally owned retail `game/` folder (containing `game.dll`, `Tumblebugs.exe`, and `media/`).

## Highlights

- **Direct Boot (Single-Game Package):** Launches straight into Tumblebugs (`GameActivity` is `MAIN/LAUNCHER`) with an in-game Quick Settings & Save Manager drawer (`⚙` or Android Back).
- **Touch-First Controls:**
  - **Smart Aim & Release (default):** Quick taps fire immediately; holding & dragging smoothly aims Tumble at 120–240 Hz with a live aim guide reticle, optional finger offset, drag-to-top cancel zone, and **two-finger tap to swap bugs (RMB)**.
  - Optional **Instant Tap** and **Aim + Dedicated FIRE** presets selectable live in Quick Settings.
  - Full Bluetooth/USB mouse, keyboard, and gamepad support, plus native Android IME dialog (`ABC`) for player profile names.
- **4:3 Crisp + Ergonomic Sidebars (default):** Preserves circular playfield geometry and exact aiming angles while placing `SWAP`, `PAD`, `II`, `⚙`, and menu-only `ABC` in garden-themed sidebars (with 1-tap toggle to **Fullscreen Fill** and left/right-handed mirroring).
- **Native Runtime & Rendering:**
  - Static x86 → C11 lifter (`tools/lift.py`) with 0 unhandled mnemonics, native MSVC 6.0 `0x19930520` C++ exception handling (`runtime/common/msvc_eh.cpp`), and static LIBCMT `_setjmp3`/`longjmp` lifting.
  - Native OpenGL 1.1 + `GL_ARB_multitexture` → OpenGL ES 2.0 renderer (`runtime/tb/gl1_shim.cpp`) + headless software rasterizer for CI verification.
  - 32-voice SEAL `audiow32.dll` software mixer backed by `miniaudio.h` (`runtime/tb/audiow32_shim.cpp`) — plays `game.dll`'s internal Ogg Vorbis streams cleanly.
  - Portable ZIP save export/import/reset (`Tumblebugs.xml`, `TBConfig.xml`, `registry.dat`) and in-app `boot.log` viewer.

## Building Locally (Host Verification)

```bash
# 1. Verify binary census, lift game.dll into 24 C11 TUs, generate PE image & icons
python3 tools/test_lifter.py
python3 tools/m0_census.py game/game.dll -o work/m0_census.json
python3 tools/lift.py game/game.dll -o generated --tus 24
python3 tools/gen_pe_image.py game/game.dll -o generated
python3 tools/extract_assets.py game/Tumblebugs.exe --out-res android/app/src/main/res

# 2. Build & run host runtime unit tests + headless game boot test
cmake -S . -B build_host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_host
./build_host/runtime_unit_tests
./build_host/tb_host_test --game-dir game --save-dir work/host_save --frames 90 --dump-png work/tb_boot_frame.png
```

## Building the Android ARM64 APK

Stage `game/media/` into `android/app/src/main/assets/media/` and run Gradle with Android SDK 34 + NDK 26.1.10909125:

```bash
mkdir -p android/app/src/main/assets/media
cp -r game/media/. android/app/src/main/assets/media/
cd android && gradle :app:assembleDebug
```

Automated CI builds are configured in [`.github/workflows/build-apk.yml`](.github/workflows/build-apk.yml) using private release `assets-v1` (`tb-assets.tar`) and persistent keystore secrets (`ANDROID_KEYSTORE_BASE64`, `ANDROID_KEYSTORE_PASSWORD`, `ANDROID_KEY_ALIAS`, `ANDROID_KEY_PASSWORD`, `ANDROID_CERT_SHA256`).
