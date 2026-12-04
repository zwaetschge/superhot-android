# SUPERHOT — Android Compatibility Port (`arm64-v8a`)

Clean-room Android (`arm64-v8a`) compatibility port for the Linux x86-64 PC edition of **SUPERHOT** (Unity `2020.3.24f1`, Mono).

> **Legal Notice:** This repository and all release APKs contain **zero** copyrighted game assets, scripts, or binaries. You must supply your own legitimately purchased Linux PC copy of SUPERHOT (`UnityPlayer.so` + `SUPERHOT_Data/`).

## Screenshots (Live on Android `arm64-v8a`, Adreno 730)

| Localized Launcher (EN / DE) | Omni-piOS Terminal (~90 FPS) | 3D Gameplay (~30 FPS, Vulkan) |
| --- | --- | --- |
| ![Launcher](docs/images/launcher-de.jpg) | ![piOS Terminal](docs/images/menu-pios.jpg) | ![3D Gameplay](docs/images/gameplay-3d.jpg) |

## Architecture

- **Clean-Room Cranelift ARM64 Lazy JIT (`jit/`)**: Loads `UnityPlayer.so` (ELF64 x86-64) directly from your own game copy and compiles x86-64 functions on-device to native ARM64 machine code with an ASLR-safe persistent disk cache (`user/jit_cache/`).
- **Native ARM64 Unity Mono (`unity-2020.3-mbe`)**: Runs all managed C# game logic (`Assembly-CSharp.dll`, `Assembly-CSharp-firstpass.dll`, etc.) natively on ARM64 via a static trampoline bridge (`runtime/src/mono_bridge.c`, `runtime/src/mono_tramp.S`).
- **Native Android Vulkan (Zero Shader Translation)**: SUPERHOT's Unity `2020.3.24f1` asset bundles already ship precompiled Vulkan SPIR-V shaders. `runtime/src/x11_vk_shim.c` forwards Unity's `-force-vulkan` renderer directly to Android's native `libvulkan.so` (`VK_KHR_xlib_surface` -> `VK_KHR_android_surface`) and provides full X11 + XInput2 (`XI_RawMotion`) keyboard/mouse/relative-look input.
- **AAudio Audio Engine**: `runtime/src/audio_pulse.c` bridges FMOD's `libpulse-simple.so.0` directly to Android AAudio (`AAUDIO_CONTENT_TYPE_MUSIC` + soft limiter, 48 kHz stereo).
- **Offline Steam Stub**: `runtime/src/steam_stub.c` provides clean-room offline Steamworks.NET stubs so the game runs without a Steam client.
- **Localized Launcher & FPS Touch Controls**: Automatic English (default) and German (`de`) localization following the Android system language, SAF folder / ZIP64 importer (automatically skipping unused Electron launcher files), on-screen FPS controls (`PadView`), plus hardware keyboard, mouse, and gamepad support.

## Controls

| Action | Touch HUD | Keyboard / Mouse | Gamepad |
| --- | --- | --- | --- |
| Move | Left virtual stick | `W` `A` `S` `D` | Left stick / D-Pad |
| Look / Aim | Drag right half of screen | Mouse | Right stick |
| Shoot / Grab | `FIRE` / tap right half | Left Click | `R1` / `R2` |
| Throw / Hotswitch | `THROW` | Right Click | `L1` / `L2` / `B` |
| Jump | `JUMP` | `Space` | `A` |
| Confirm (piOS menu) | `ENTER` | `Enter` | `Enter` / `A` |
| Pause / Back | `ESC` | `Esc` | `Start` |

## Building from Source

```bash
./build.sh
```

The build produces a signed clean-room Lazy JIT APK in `out/SUPERHOT-Android-Lazy-<version>.apk` plus `out/SHA256SUMS.txt`.

Before committing or releasing, verify the clean-tree audit:

```bash
python3 scripts/audit-clean-tree.py
```

## Installing Game Files on Android

1. Install `SUPERHOT-Android-Lazy-*.apk` on an `arm64-v8a` Android 10+ (API 29+) device with Vulkan 1.1 support.
2. Open the **SUPERHOT** launcher and tap **Import Game Folder…** (select your Linux PC `SUPERHOT` directory containing `UnityPlayer.so` and `SUPERHOT_Data/`) or **Import ZIP Pack…**.
3. Alternatively, copy `UnityPlayer.so` and `SUPERHOT_Data/` via USB/ADB into `/sdcard/Android/data/ch.plum.superhot/files/game/`.
4. Tap **PLAY** (first launch warms the on-device ARM64 JIT cache; subsequent launches start quickly).
