#!/bin/sh
# Builds the telemetry-free Android arm64 core and the launcher bundle the Gradle release
# type consumes (build/launcher-release). The debug build keeps its own tree: build/launcher,
# filled by tools/make_launcher_bundle.sh with ZB_DISABLE_TELEMETRY off.
#
# ZB_DISABLE_TELEMETRY=ON compiles out the runtime report, the hang watchdog (its periodic
# sampling thread), the GL census, the frame probe and zb::log, so a shipped APK carries no
# diagnostic work on the guest's hot paths.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build/android-arm64-release"
NDK=${NDK:-$ROOT/../../../../AppData/Local/Android/Sdk/ndk/29.0.14206865}
if [ ! -d "$NDK" ]; then
    if [ -d "${ANDROID_HOME:-}/ndk" ]; then
        NDK=$(ls -d "$ANDROID_HOME"/ndk/* 2>/dev/null | sort -V | tail -n 1)
    elif [ -d "${LOCALAPPDATA:-}/Android/Sdk/ndk" ]; then
        NDK=$(ls -d "$LOCALAPPDATA"/Android/Sdk/ndk/* 2>/dev/null | sort -V | tail -n 1)
    elif [ -d "$HOME/android-ndk-r29" ]; then
        NDK="$HOME/android-ndk-r29"
    fi
fi
if [ -z "${NDK:-}" ] || [ ! -d "$NDK" ]; then
    echo "no Android NDK found; set NDK to the r29 install" >&2
    exit 1
fi

BOOST="$ROOT/build/boost-headers"
if [ ! -d "$BOOST/boost" ]; then
    echo "missing $BOOST/boost; the debug configure fills it (see CLAUDE.md)" >&2
    exit 1
fi

CMAKE=${CMAKE:-$(ls -d "${LOCALAPPDATA:-$HOME}/Android/Sdk/cmake"/*/bin/cmake.exe 2>/dev/null | sort -V | tail -n 1)}
NINJA=${NINJA:-$(dirname "$CMAKE")/ninja.exe}
if [ -z "${CMAKE:-}" ] || [ ! -x "$CMAKE" ]; then
    echo "no cmake found; set CMAKE to the SDK cmake binary" >&2
    exit 1
fi

"$CMAKE" -S "$ROOT" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DCMAKE_BUILD_TYPE=Release \
    -DZB_BUILD_TESTS=OFF \
    -DZB_DISABLE_TELEMETRY=ON \
    -DBoost_INCLUDE_DIR="$BOOST" \
    -DCMAKE_MAKE_PROGRAM="$NINJA"

"$NINJA" -C "$BUILD" zbridge zbproxy

ZB_ANDROID_BUILD="$BUILD" ZB_LAUNCHER_OUT="$ROOT/build/launcher-release" \
    "$ROOT/tools/make_launcher_bundle.sh"
