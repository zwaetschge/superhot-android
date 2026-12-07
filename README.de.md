# SUPERHOT — Android-Kompatibilitätsport (`arm64-v8a`)

**[English (README.md)](README.md)**

Clean-Room Android-Port (`arm64-v8a`) für die Linux-x86-64-PC-Version von **SUPERHOT** (Unity `2020.3.24f1`, Mono) — verfügbar als fertige **100 % Clean-Room Lazy-JIT APK** sowie als reproduzierbarer **Self-Build ARM64 AOT**-Pfad (mit automatischem Lazy-JIT-Fallback).

> **Rechtlicher Hinweis:** Dieses Repository und alle vorgebauten Lazy-JIT-Release-APKs enthalten **keinerlei** urheberrechtlich geschützte Spieldateien, Skripte oder Assets. Du benötigst deine eigene legal erworbene Linux-PC-Version von SUPERHOT (`UnityPlayer.so` + `SUPERHOT_Data/`).

## Screenshots (Live auf Android `arm64-v8a`, Adreno 730)

| Zweisprachiger Launcher (DE / EN) | Omni-piOS Terminal (~90 FPS) | 3D-Gameplay (~30 FPS, Vulkan) |
| --- | --- | --- |
| ![Launcher](docs/images/launcher-de.jpg) | ![piOS Terminal](docs/images/menu-pios.jpg) | ![3D-Gameplay](docs/images/gameplay-3d.jpg) |

## Architektur

- **Dual-Mode-Ausführung (Lazy JIT + Self-Build ARM64 AOT)**:
  - **Clean-Room Cranelift ARM64 Lazy JIT (`jit/`)**: Lädt `UnityPlayer.so` (ELF64 x86-64) direkt aus deiner eigenen Spielkopie und kompiliert x86-64-Funktionen auf dem Gerät in einen ASLR-sicheren persistenten Festplattencache (`user/jit_cache/`).
  - **Self-Build ARM64 AOT (`./build.sh --aot "/pfad/zu/SUPERHOT"`)**: Vorkompiliert deine eigene `UnityPlayer.so` auf allen CPU-Kernen deines PCs zu optimiertem `aarch64-linux-android`-Maschinencode direkt in `assets/aot/` der APK — kein JIT-Warmup beim Erststart, mit nahtlosem Lazy-JIT-Fallback für nicht-geerntete dynamische Sprungziele.
- **Natives ARM64 Unity Mono (`unity-2020.3-mbe`)**: Führt die gesamte C#-Spiellogik (`Assembly-CSharp.dll` usw.) nativ auf ARM64 aus.
- **Natives Android-Vulkan + Custom-Vulkan-Treiber**: Unterstützt `Auto | System | Benutzerdefiniert (.zip / .so via libadrenotools)` direkt im Launcher.
- **Nativer Controller & Touch-Overlay**: Virtuelles Linux-`evdev`-Xbox-360-Gamepad (`/dev/input/event99` + `libudev`-Hotplug) für SUPERHOTs natives `InControl`-Profil mit Analogsticks & Triggern, plus Touch-Modus (`Auto | Immer an | Aus`) inkl. **WECHSEL** (`E`) und **NEUSTART** (`R`).
- **AAudio-Sound & Offline-Steam-Stub**: Leitet FMOD (`libpulse-simple.so.0`) direkt an Android AAudio (`48 kHz` Stereo) weiter.

## Selbst bauen (Docker — Linux & Windows WSL2)

### Variante A: Clean-Room Lazy-JIT APK (ohne PC-Spieldateien beim Build)

```bash
./build.sh --lazy
# Ergebnis: out/SUPERHOT-Android-Lazy-<version>.apk + out/SHA256SUMS.txt
```

### Variante B: Self-Build ARM64 AOT APK (mit automatischem Lazy-JIT-Fallback)

Vorkompiliert deine eigene lokale Linux-PC-`UnityPlayer.so` in optimierten ARM64-Maschinencode innerhalb einer lokalen AOT-APK (lokale AOT-APKs nicht weiterverteilen):

```bash
./build.sh --aot "/pfad/zu/SUPERHOT"
# Ergebnis: out/SUPERHOT-Android-AOT-<version>.apk + out/SHA256SUMS.txt
```

Clean-Tree-Audit vor Commits/Releases:

```bash
python3 scripts/audit-clean-tree.py
```

## Spieldateien auf Android installieren

1. `SUPERHOT-Android-Lazy-*.apk` aus den [GitHub Releases](https://github.com/zwaetschge/superhot-android/releases) (oder deine lokal gebaute `SUPERHOT-Android-AOT-*.apk`) auf einem Android-10+-Gerät (`arm64-v8a`, Vulkan 1.1) installieren.
2. Im **SUPERHOT**-Launcher auf **Spielordner importieren…** (Ordner mit `UnityPlayer.so` und `SUPERHOT_Data/`) oder **ZIP-Paket importieren…** tippen.
3. Alternativ per USB/ADB nach `/sdcard/Android/data/ch.plum.superhot/files/game/` kopieren und auf **SPIELEN** tippen.
