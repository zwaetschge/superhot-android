# SUPERHOT — Android Compatibility Port (`arm64-v8a`)

## Architecture
- **Engine**: Unity `2020.3.24f1` (Linux x86-64 Mono, `SUPERHOT.x86_64` + `UnityPlayer.so` + `SUPERHOT_Data/`).
- **Clean-Room Lazy JIT (`./build.sh`)**: Contains ZERO copyrighted game files or lifted code.
  - **x86-64 ELF Engine (`UnityPlayer.so`)**: Loaded directly from the user's own PC/Linux copy and compiled on-device to native ARM64 via Cranelift (`jit/` -> `libshjit.a`) with persistent ASLR-safe disk cache (`user/jit_cache/`) and DWARF `.eh_frame` C++ exception handling.
  - **C# Managed Scripts (`Assembly-CSharp.dll`, etc.)**: Executed 100% natively on cross-compiled ARM64 `Unity-Technologies/mono` (`unity-2020.3-mbe`, Boehm GC) via `runtime/src/mono_bridge.c` + `runtime/src/mono_tramp.S`.
  - **Graphics**: Native Unity Vulkan (`-force-vulkan`, SPIR-V shaders already compiled in `SUPERHOT_Data`) directly on Android `libvulkan.so` via a thin `VK_KHR_xlib_surface` -> `VK_KHR_android_surface` WSI shim (`runtime/src/x11_vk_shim.c`).
  - **Audio**: FMOD `libpulse-simple.so.0` shim -> Android AAudio (`AAUDIO_CONTENT_TYPE_MUSIC` + soft limiter) (`runtime/src/audio_pulse.c`).
  - **Input**: Fake X11/XI2/Xrandr shim backed by Android `ANativeWindow`, FPS touch overlay (`PadView`), hardware XInput/Android gamepads, and keyboard/mouse.
  - **Steam**: Clean-room offline stub (`runtime/src/steam_stub.c`).

## Repository Rules
- **Never commit copyrighted game files or build outputs**: `third_party/`, `build/`, `work/`, `out/`, `jit/target/`, `*.apk`, `*.so`, `*.keystore` are gitignored.
- **Clean-tree audit**: Run `python3 scripts/audit-clean-tree.py` before every release; it must pass with 0 findings.
- **Launcher localization (EN/DE)**: All Android launcher UI texts (including importer/error messages) must be localized in English (`res/values/strings.xml`, default) and German (`res/values-de/strings.xml`) following the Android system language; never hardcode single-language UI strings in Java/Kotlin.
