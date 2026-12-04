#!/bin/sh
# Cross-compile Unity-Technologies/mono (unity-2020.3-mbe, Boehm GC) for Android arm64-v8a.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${ANDROID_SDK:-/sdk}
NDK=$SDK/ndk/27.3.13750724
TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
BD=$ROOT/build/mono-android
SRC=$ROOT/third_party/mono

if [ ! -f "$SRC/configure" ]; then
  echo "== running autogen.sh in $SRC"
  (cd "$SRC" && NOCONFIGURE=1 ./autogen.sh)
fi

mkdir -p "$BD"
cd "$BD"

export CC="$TC/aarch64-linux-android29-clang"
export CXX="$TC/aarch64-linux-android29-clang++"
export AR="$TC/llvm-ar"
export RANLIB="$TC/llvm-ranlib"
export STRIP="$TC/llvm-strip"
export LD="$TC/ld.lld"
export CFLAGS="-O2 -march=armv8.2-a -fPIC -fno-strict-aliasing -fwrapv -DANDROID -D__ANDROID__ -Wno-error -Wno-implicit-function-declaration -Wno-int-conversion -Wno-incompatible-function-pointer-types"
export CXXFLAGS="$CFLAGS"
export LDFLAGS="-Wl,-z,max-page-size=16384"

if [ ! -f "$BD/Makefile" ]; then
  "$SRC/configure" \
    --host=aarch64-linux-android \
    --build=x86_64-pc-linux-gnu \
    --with-gc=boehm \
    --with-sgen=no \
    --enable-btls=no \
    --disable-nls \
    --disable-mcs-build \
    --without-ikvm-native \
    --with-sigaltstack=no \
    --enable-static \
    --disable-shared \
    --disable-boehm-debug \
    mono_cv_uscore=no \
    ac_cv_func_shm_open_working_with_mmap=no \
    ac_cv_func_getpwuid_r=no \
    ac_cv_func_getgrgid_r=no \
    ac_cv_header_sys_ipc_h=no \
    ac_cv_header_sys_sem_h=no \
    ac_cv_header_sys_shm_h=no
fi

J=${JOBS:-12}
make -C mono/eglib -j$J
make -C external/bdwgc -j$J
make -C mono/utils -j$J
make -C mono/metadata -j$J libmonoruntimebdwgc.la libmonoruntimebdwgc-static.la libmonoruntime-config.la
mkdir -p /tmp/shbin && ln -sf "$(command -v python3)" /tmp/shbin/python
export PATH="/tmp/shbin:$PATH"
git config --global --add safe.directory '*' 2>/dev/null || true
make -C mono/arch -j$J
make -C mono/mini version.h cpu-arm64.h
make -C mono/mini -j$J libmonobdwgc-2.0.la

echo "=== BUILT MONO ARM64 STATIC LIBS ==="
find "$BD" -name '*.a' -exec ls -lh {} \;
