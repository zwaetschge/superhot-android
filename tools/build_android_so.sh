#!/usr/bin/env bash
# Cross-compile libsuperhot.so (arm64-v8a) for Android using NDK 27 + Cranelift ARM64 JIT + Native ARM64 Mono + libadrenotools.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/sdk}}"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK:-}}"
if [ -z "$NDK" ]; then
    for cand in "$SDK/ndk/27.3.13750724" /sdk/ndk/27.3.13750724 /opt/android-sdk/ndk/27.3.13750724 /opt/android-ndk; do
        if [ -d "$cand" ]; then NDK="$cand"; break; fi
    done
fi
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++"
STRIP="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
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

# Build libadrenotools (Custom Vulkan Driver loader + 4 16-KiB aligned hook .so libraries)
ADRENO_SRC="$ROOT/third_party/libadrenotools"
if [ ! -f "$ADRENO_SRC/CMakeLists.txt" ]; then
    mkdir -p "$ROOT/third_party"
    git clone --depth 1 --recursive https://github.com/bylaws/libadrenotools.git "$ADRENO_SRC"
fi
ADRENO_BD="$ROOT/build/adrenotools-arm64"
CMAKE="$(ls -d "$SDK"/cmake/*/bin/cmake 2>/dev/null | sort -V | tail -n 1 || command -v cmake)"
NINJA="$(ls -d "$SDK"/cmake/*/bin/ninja 2>/dev/null | sort -V | tail -n 1 || command -v ninja)"
"$CMAKE" -S "$ADRENO_SRC" -B "$ADRENO_BD" -G Ninja \
    -DCMAKE_MAKE_PROGRAM="$NINJA" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
    "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384" \
    > "$OBJ_DIR/adrenotools.cmake.log" 2>&1 || { tail -30 "$OBJ_DIR/adrenotools.cmake.log"; exit 1; }
"$NINJA" -C "$ADRENO_BD" -j8 adrenotools main_hook file_redirect_hook gsl_alloc_hook hook_impl
for h in libmain_hook.so libfile_redirect_hook.so libgsl_alloc_hook.so libhook_impl.so; do
    SRC="$(find "$ADRENO_BD" -name "$h" | head -n1)"
    [ -n "$SRC" ] && "$STRIP" --strip-unneeded -o "$OUT_DIR/$h" "$SRC"
done
ADRENO_A="$(find "$ADRENO_BD" -name libadrenotools.a | head -n1)"
NSBYPASS_A="$(find "$ADRENO_BD" -name liblinkernsbypass.a | head -n1)"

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

echo "[CXX] vk_driver.cpp"
"$CXX" -O2 -g -fPIC -std=c++17 -D__ANDROID__ -DSH_ADRENOTOOLS=1 \
    -I"$ADRENO_SRC/include" \
    -c "$ROOT/android/native/vk_driver.cpp" -o "$OBJ_DIR/vk_driver.o"
OBJS+=("$OBJ_DIR/vk_driver.o")

echo "[AS] mono_tramp.S"
"$CC" -fPIC -c "$ROOT/runtime/src/mono_tramp.S" -o "$OBJ_DIR/mono_tramp.o"
OBJS+=("$OBJ_DIR/mono_tramp.o")

echo "[LD] libsuperhot.so"
"$CXX" -shared -fPIC \
    "${OBJS[@]}" \
    "$JIT_LIB" \
    -Wl,--whole-archive "$MONO_LIB" -Wl,--no-whole-archive \
    "$ADRENO_A" "$NSBYPASS_A" \
    -Wl,--exclude-libs,libadrenotools.a:liblinkernsbypass.a \
    -Wl,--export-dynamic \
    -Wl,-z,max-page-size=16384 \
    -Wl,-z,common-page-size=16384 \
    -Wl,-z,noexecstack \
    -landroid -laaudio -llog -lz -lm -ldl -static-libstdc++ \
    -o "$OUT_DIR/libsuperhot.so"

ls -lh "$OUT_DIR"
