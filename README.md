# Tumblebugs Android Port (`tumblebugs-recomp`)

Standalone native **Android ARM64 (`arm64-v8a`)** port of **Tumblebugs** (Wildfire Studios / GameHouse, 2005) — the classic backyard match-3 marble shooter puzzle game, running natively on Android via static x86-to-C11 recompilation with OpenGL ES 2.0 graphics, full audio, and fullscreen 1:1 touch controls.

## Preview

| Main Menu | Level Select | Gameplay |
| :---: | :---: | :---: |
| ![Tumblebugs Android Main Menu](docs/screenshots/main-menu.jpg) | ![Tumblebugs Android Level Select Map](docs/screenshots/level-select.jpg) | ![Tumblebugs Android Round 1-1 Gameplay](docs/screenshots/gameplay.jpg) |

## Game Details

| Field | Details |
|---|---|
| Title | Tumblebugs |
| Original Release | 2005 (Windows PC) |
| Developer / Publisher | Wildfire Studios / GameHouse (RealNetworks) |
| Genre | Match-3 / Marble Shooter Puzzle |
| Android Target | Android 7.0+ (`arm64-v8a`, fullscreen OpenGL ES 2.0) |
| Game Modes | Story Mode (4 backyards, 12 levels), Time Trial Mode, Bonus Rounds |
| Content | Full retail game (39 maps, profiles, high scores, music & SFX) |

## About Tumblebugs

The Evil Black Bug Empire is marching through the neighborhood backyards, capturing Tumblebugs and herding them underground. Playing as **Tumble**, you launch colored helper bugs to form chains of three or more and free your friends before they reach the Black Bugs' lair.

Progress through **Story Mode** across four backyards (12 levels with multiple rounds and comic story interludes) or test your endurance on unlocked maps in **Time Trial Mode**. Collect power-ups along the way — including **Rewind**, **Stop**, **Fast Forward**, **Ballistic Bugs**, **Wild Bugs**, **Star Bug**, **Blossom Bug**, **Color Burst**, and **E-X-T-R-A** letters — and chain combos and gap shots for high scores.

## Download & Install

Download the self-contained ARM64 APK (`tumblebugs-arm64-debug.apk`) from the [`latest-apk`](https://github.com/samperez10/tumblebugs-recomp/releases/tag/latest-apk) release and install it on any ARM64 Android 7.0+ device.

## Controls

| Action | Input |
|---|---|
| Fire | Tap anywhere on the playfield |
| Aim & fire | Hold and drag, then lift |
| Cancel shot | Drag into the top HUD bar and lift |
| Swap bugs | Two-finger tap anywhere |
| Switch pads | Shoot the blue switch-spheres |
| Menu / Options | Tap top-right `MENU` |
| Text input | Native Android keyboard opens automatically on in-game input boxes |
| Back | Dismiss keyboard, pause (`P`) in gameplay, or exit prompt on menus |
| Mouse / Gamepad | Hover/stick to aim, LMB/`A` fire, scroll/`B`/`X`/`R1` swap, `Space`/`Y`/`L1` switch pad |

## Build from Source

Building locally requires the retail `game/` folder (`game.dll`, `Tumblebugs.exe`, `media/`), which CI fetches automatically from release `assets-v1`.

### Host

```bash
python3 tools/test_lifter.py
python3 tools/m0_census.py game/game.dll -o work/m0_census.json
python3 tools/lift.py game/game.dll -o generated --tus 24
python3 tools/gen_pe_image.py game/game.dll -o generated
python3 tools/extract_assets.py game/Tumblebugs.exe -o android/app/src/main/res

cmake -S . -B build_host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_host
./build_host/runtime_unit_tests
./build_host/tb_host_test --game-dir game --save-dir work/host_save --playtest
```

### Android APK

Requires Android SDK 34 and NDK `26.1.10909125`:

```bash
mkdir -p android/app/src/main/assets/media
cp -r game/media/. android/app/src/main/assets/media/
cd android && gradle :app:assembleDebug
```

CI builds run via [`.github/workflows/build-apk.yml`](.github/workflows/build-apk.yml) and publish to `latest-apk`.
