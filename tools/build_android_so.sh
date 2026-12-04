#!/usr/bin/env bash
# Cross-compile libsuperhot.so (arm64-v8a) for Android using NDK 27 + Cranelift ARM64 JIT + Native ARM64 Mono.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK:-}}"
if [ -z "$NDK" ]; then
    for cand in /sdk/ndk/27.3.13750724 /opt/android-sdk/ndk/27.3.13750724 /opt/android-ndk; do
        if [ -d "$cand" ]; then NDK="$cand"; break; fi
    done
fi
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
if [ ! -x "$CC" ]; then
    echo "ERROR: NDK clang not found at $CC" >&2
    exit 1
fi

JIT_LIB="$ROOT/jit/target/aarch64-linux-android/release/libshjit.a"
MONO_LIB="$ROOT/build/mono-android/mono/mini/.libs/libmonobdwgc-2.0.a"
if [ ! -f "$JIT_LIB" ]; then
    echo "ERROR: $JIT_LIB missing" >&2
    exit 1
fi
if [ ! -f "$MONO_LIB" ]; then
    echo "ERROR: $MONO_LIB missing" >&2
    exit 1
fi

OUT_DIR="$ROOT/android/app/src/main/jniLibs/arm64-v8a"
OBJ_DIR="$ROOT/build/android-obj"
mkdir -p "$OUT_DIR" "$OBJ_DIR"

CFLAGS=(
    -O2 -g -fPIC -D__ANDROID__ -D_GNU_SOURCE
    -I"$ROOT/runtime/src"
    -Wall -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare
)

SRCS=(
    "$ROOT/runtime/src/elf_loader.c"
    "$ROOT/runtime/src/elf_eh.c"
    "$ROOT/runtime/src/sysv_libc.c"
    "$ROOT/runtime/src/mono_bridge.c"
    "$ROOT/runtime/src/x11_vk_shim.c"
    "$ROOT/runtime/src/audio_pulse.c"
    "$ROOT/runtime/src/steam_stub.c"
    "$ROOT/android/native/android_main.c"
)

OBJS=()
for s in "${SRCS[@]}"; do
    base="$(basename "$s" .c)"
    obj="$OBJ_DIR/${base}.o"
    echo "[CC] $base.c"
    "$CC" "${CFLAGS[@]}" -c "$s" -o "$obj"
    OBJS+=("$obj")
done

echo "[AS] mono_tramp.S"
"$CC" -fPIC -c "$ROOT/runtime/src/mono_tramp.S" -o "$OBJ_DIR/mono_tramp.o"
OBJS+=("$OBJ_DIR/mono_tramp.o")

echo "[LD] libsuperhot.so"
"$CC" -shared -fPIC \
    "${OBJS[@]}" \
    "$JIT_LIB" \
    -Wl,--whole-archive "$MONO_LIB" -Wl,--no-whole-archive \
    -Wl,--export-dynamic \
    -Wl,-z,max-page-size=16384 \
    -Wl,-z,noexecstack \
    -landroid -laaudio -llog -lz -lm -ldl -lc++_static -lc++abi \
    -o "$OUT_DIR/libsuperhot.so"

ls -lh "$OUT_DIR/libsuperhot.so"
