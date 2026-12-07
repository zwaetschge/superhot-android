#!/usr/bin/env bash
# Reproducible clean-room Lazy JIT Android APK build for SUPERHOT (arm64-v8a).
# Contains ZERO copyrighted game files; compiles Cranelift ARM64 JIT + native ARM64 Unity Mono + runtime + APK.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
VERSION="${SH_VERSION:-0.1.1}"
IMAGE="${SH_BUILD_IMAGE:-fc2-build:1}"
MONO_IMAGE="${SH_MONO_IMAGE:-tf-build:1}"

echo "==> [1/4] Building Cranelift ARM64 Lazy JIT (libshjit.a)"
docker run --rm -v "$ROOT:/w" -w /w/jit "$IMAGE" \
    cargo build --release --target aarch64-linux-android

if [ ! -f "$ROOT/build/mono-android/mono/mini/.libs/libmonobdwgc-2.0.a" ]; then
    echo "==> [2/4] Cross-compiling Unity Mono 2020.3 (arm64-v8a)"
    if [ ! -d "$ROOT/third_party/mono/.git" ]; then
        mkdir -p "$ROOT/third_party"
        git clone --depth 1 -b unity-2020.3-mbe https://github.com/Unity-Technologies/mono.git "$ROOT/third_party/mono"
        git -C "$ROOT/third_party/mono" submodule update --init --depth 1 external/bdwgc
        git -C "$ROOT/third_party/mono/external/bdwgc" submodule update --init --depth 1
    fi
    docker run --rm -v "$ROOT:/w" -w /w "$MONO_IMAGE" sh /w/tools/build_mono_android.sh
else
    echo "==> [2/4] Reusing prebuilt ARM64 Mono (build/mono-android/mono/mini/.libs/libmonobdwgc-2.0.a)"
fi

echo "==> [3/4] Cross-compiling libsuperhot.so (arm64-v8a)"
docker run --rm -v "$ROOT:/w" -w /w "$IMAGE" bash /w/tools/build_android_so.sh

echo "==> [4/4] Assembling signed Android APK"
python3 "$ROOT/tools/make_icon.py"
if [ -z "${SH_KEYSTORE:-}" ]; then
    mkdir -p "$ROOT/work"
    if [ ! -f "$ROOT/work/release.keystore" ]; then
        docker run --rm -v "$ROOT:/w" "$IMAGE" \
            keytool -genkeypair -v -keystore /w/work/release.keystore -storepass android -keypass android \
            -alias superhot -keyalg RSA -keysize 2048 -validity 10000 \
            -dname "CN=SuperhotAndroid, O=LocalBuild" >/dev/null 2>&1
    fi
    SH_KEYSTORE="/w/work/release.keystore"
    SH_KEYSTORE_PASSWORD="android"
    SH_KEY_ALIAS="superhot"
    SH_KEY_PASSWORD="android"
fi
docker run --rm -v "$ROOT:/w" -w /w/android \
    -e ANDROID_HOME=/sdk -e ANDROID_SDK_ROOT=/sdk \
    -e SH_KEYSTORE="$SH_KEYSTORE" \
    -e SH_KEYSTORE_PASSWORD="${SH_KEYSTORE_PASSWORD:-}" \
    -e SH_KEY_ALIAS="${SH_KEY_ALIAS:-}" \
    -e SH_KEY_PASSWORD="${SH_KEY_PASSWORD:-}" \
    "$IMAGE" \
    bash -c '
set -euo pipefail
echo "sdk.dir=/sdk" > local.properties
./gradlew assembleRelease --no-daemon
BT="$(ls -d /sdk/build-tools/* | sort -V | tail -n 1)"
"$BT/zipalign" -P 16 -f 4 app/build/outputs/apk/release/app-release.apk /tmp/sh-aligned.apk
"$BT/apksigner" sign --v2-signing-enabled true --v3-signing-enabled true --v4-signing-enabled false \
    --ks "$SH_KEYSTORE" --ks-pass "pass:$SH_KEYSTORE_PASSWORD" \
    --ks-key-alias "$SH_KEY_ALIAS" --key-pass "pass:$SH_KEY_PASSWORD" \
    --out app/build/outputs/apk/release/app-release.apk /tmp/sh-aligned.apk
"$BT/zipalign" -c -P 16 4 app/build/outputs/apk/release/app-release.apk
"$BT/apksigner" verify --verbose app/build/outputs/apk/release/app-release.apk | head -n 10
'

mkdir -p "$ROOT/out"
cp "$ROOT/android/app/build/outputs/apk/release/app-release.apk" \
   "$ROOT/out/SUPERHOT-Android-Lazy-${VERSION}.apk"
(cd "$ROOT/out" && sha256sum "SUPERHOT-Android-Lazy-${VERSION}.apk" > SHA256SUMS.txt)
ls -lh "$ROOT/out/SUPERHOT-Android-Lazy-${VERSION}.apk"
cat "$ROOT/out/SHA256SUMS.txt"
