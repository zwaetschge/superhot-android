# SUPERHOT — Android Compatibility Port (`arm64-v8a`)

**[Deutsch (README.de.md)](README.de.md)**

Clean-room Android (`arm64-v8a`) compatibility port for the Linux x86-64 PC edition of **SUPERHOT** (Unity `2020.3.24f1`, Mono), offering **both** a prebuilt 100% clean-room **Lazy JIT APK** and a reproducible **Self-Build ARM64 AOT APK** path (with automatic Lazy-JIT fallback).

> **Legal Notice:** This repository and all prebuilt Lazy-JIT release APKs contain **zero** copyrighted game assets, scripts, or binaries. You must supply your own legitimately purchased Linux PC copy of SUPERHOT (`UnityPlayer.so` + `SUPERHOT_Data/`).

## Screenshots (Live on Android `arm64-v8a`, Adreno 730)

| Localized Launcher (EN / DE) | Omni-piOS Terminal (~90 FPS) | 3D Gameplay (~30 FPS, Vulkan) |
| --- | --- | --- |
| ![Launcher](docs/images/launcher-de.jpg) | ![piOS Terminal](docs/images/menu-pios.jpg) | ![3D Gameplay](docs/images/gameplay-3d.jpg) |

## Architecture

- **Dual-Mode Execution (Lazy JIT + Self-Build ARM64 AOT)**:
  - **Clean-Room Cranelift ARM64 Lazy JIT (`jit/`)**: Loads `UnityPlayer.so` (ELF64 x86-64) directly from your own game copy and compiles x86-64 functions on-device into an ASLR-safe persistent disk cache (`user/jit_cache/`).
  - **Self-Build ARM64 AOT (`./build.sh --aot "/path/to/SUPERHOT"`)**: Cross-compiles your own `UnityPlayer.so` across all PC CPU cores into optimized `aarch64-linux-android` code bundled inside `assets/aot/` for zero first-launch warmup, while keeping Lazy JIT active as an automatic fallback for any unharvested function.
- **Native ARM64 Unity Mono (`unity-2020.3-mbe`)**: Runs all managed C# game logic (`Assembly-CSharp.dll`, `Assembly-CSharp-firstpass.dll`, etc.) natively on ARM64 via a static trampoline bridge (`runtime/src/mono_bridge.c`, `runtime/src/mono_tramp.S`).
- **Native Android Vulkan + Custom Vulkan Driver Support**: SUPERHOT's Unity `2020.3.24f1` asset bundles already ship precompiled Vulkan SPIR-V shaders. Supports `Auto | System | Custom (.zip / .so via libadrenotools)` driver selection in the launcher.
- **Native Gamepad & FPS Touch Controls**: Virtual Linux `evdev` Xbox 360 gamepad (`/dev/input/event99` + `libudev` hotplug) feeds Unity's native `InControl` Xbox 360 profile directly with analog sticks, triggers, and buttons, plus auto-hiding touch controls (`Auto | Always On | Off`) with **SWITCH** (`E`) and **RESTART** (`R`).
- **AAudio Audio Engine & Offline Steam Stub**: Bridges FMOD's `libpulse-simple.so.0` to Android AAudio (`48 kHz` stereo) and provides clean-room offline Steamworks.NET stubs.

## Controls

| Action | Touch HUD (EN / DE) | Keyboard / Mouse | Native Gamepad (Xbox 360) |
| --- | --- | --- | --- |
| Move | Left virtual stick | `W` `A` `S` `D` | Left Stick |
| Look / Aim | Drag right half of screen | Mouse | Right Stick |
| Shoot / Grab | `FIRE` / `FEUER` / tap | Left Click | `RT` / `RB` |
| Throw | `THROW` / `WURF` | Right Click | `LT` / `LB` / `X` |
| Hotswitch | `SWITCH` / `WECHSEL` | `E` | `Y` / `LB` |
| Restart / Reload | `RESTART` / `NEUSTART` (hold) | `R` (hold) | `Back` (hold) |
| Jump | `JUMP` / `SPRUNG` | `Space` | `A` |
| Confirm (piOS) | `ENTER` | `Enter` | `A` |
| Pause / Back | `ESC` | `Esc` | `Start` |

## Building from Source (Docker — Linux & Windows WSL2)

### Option A: Clean-Room Lazy JIT APK (No PC Game Files Needed)

```bash
./build.sh --lazy
# Output: out/SUPERHOT-Android-Lazy-<version>.apk + out/SHA256SUMS.txt
```

### Option B: Self-Build ARM64 AOT APK (With Automatic Lazy-JIT Fallback)

Precompiles your own local Linux PC `UnityPlayer.so` into optimized `aarch64-linux-android` code bundled inside the APK (do not redistribute AOT APKs compiled from your own copy):

```bash
./build.sh --aot "/path/to/SUPERHOT"
# Output: out/SUPERHOT-Android-AOT-<version>.apk + out/SHA256SUMS.txt
```

Before committing or releasing, verify the clean-tree audit:

```bash
python3 scripts/audit-clean-tree.py
```

## Installing Game Files on Android

1. Install `SUPERHOT-Android-Lazy-*.apk` from [GitHub Releases](https://github.com/zwaetschge/superhot-android/releases) (or your self-built `SUPERHOT-Android-AOT-*.apk`) on an `arm64-v8a` Android 10+ (API 29+) device with Vulkan 1.1 support.
2. Open the **SUPERHOT** launcher and tap **Import Game Folder…** (select your Linux PC `SUPERHOT` directory containing `UnityPlayer.so` and `SUPERHOT_Data/`) or **Import ZIP Pack…**.
3. Alternatively, copy `UnityPlayer.so` and `SUPERHOT_Data/` via USB/ADB into `/sdcard/Android/data/ch.plum.superhot/files/game/`.
4. Tap **PLAY**.
