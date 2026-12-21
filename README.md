# tumblebugs-recomp

Standalone native ARM64 (`arm64-v8a`) Android port of **Tumblebugs** (2005). Install the APK from the `latest-apk` release and play.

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

Requires the `game/` folder (`game.dll`, `Tumblebugs.exe`, `media/`), which CI pulls automatically from release `assets-v1`.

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
