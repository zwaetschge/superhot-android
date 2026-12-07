# Reproducible clean-room Android build container for SUPERHOT (Lazy JIT & Self-Build AOT)
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive \
    ANDROID_SDK_ROOT=/sdk \
    ANDROID_HOME=/sdk \
    RUSTUP_HOME=/opt/rustup \
    CARGO_HOME=/opt/cargo \
    PATH="/opt/cargo/bin:/sdk/cmdline-tools/latest/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

RUN apt-get update && apt-get install -y --no-install-recommends \
    autoconf automake bash ca-certificates clang cmake curl git libtool \
    lld make ninja-build openjdk-17-jdk-headless pkg-config python3 unzip zip && \
    rm -rf /var/lib/apt/lists/*

RUN curl -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain stable --profile minimal && \
    rustup target add aarch64-linux-android

RUN mkdir -p /sdk/cmdline-tools && \
    curl -sSL https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip -o /tmp/cmd.zip && \
    unzip -q /tmp/cmd.zip -d /sdk/cmdline-tools && \
    mv /sdk/cmdline-tools/cmdline-tools /sdk/cmdline-tools/latest && \
    rm -f /tmp/cmd.zip && \
    yes | sdkmanager --licenses >/dev/null && \
    sdkmanager "platforms;android-35" "build-tools;35.0.0" "ndk;27.3.13750724" "cmake;3.31.6"

WORKDIR /w
CMD ["bash", "/w/build.sh", "--lazy"]
