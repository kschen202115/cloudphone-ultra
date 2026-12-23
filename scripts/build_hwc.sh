#!/usr/bin/env bash
# Build the custom Redroid HWC2 HAL module (hwcomposer.redroid.so) with the
# Android NDK.  No AOSP tree / repo sync / Soong needed: the module only uses
# the public HWC2 C API headers bundled in hwc_patch/include plus liblog.
#
# Usage: scripts/build_hwc.sh [output_dir]
# Env:   ANDROID_NDK_HOME  path to an existing Android NDK (r25b or newer)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${1:-${ROOT}/deploy/artifacts}"
NDK_VERSION="${NDK_VERSION:-r25b}"

find_ndk() {
    local c
    for c in "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" \
             "/opt/android-ndk-${NDK_VERSION}" "${HOME}/android-ndk-${NDK_VERSION}" \
             "/content/android-ndk-${NDK_VERSION}"; do
        if [ -n "$c" ] && [ -d "$c/toolchains/llvm/prebuilt" ]; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

NDK="$(find_ndk || true)"
if [ -z "$NDK" ]; then
    CACHE="${CLOUDPHONE_CACHE:-/opt/cloudphone/src}"
    mkdir -p "$CACHE"
    ZIP="${CACHE}/android-ndk-${NDK_VERSION}-linux.zip"
    NDK="${CACHE}/android-ndk-${NDK_VERSION}"
    if [ ! -d "$NDK" ]; then
        echo "[hwc] downloading Android NDK ${NDK_VERSION} (about 700 MB)..."
        curl -fL --retry 3 -o "$ZIP" \
            "https://dl.google.com/android/repository/android-ndk-${NDK_VERSION}-linux.zip"
        unzip -q -o "$ZIP" -d "$CACHE"
        rm -f "$ZIP"
    fi
fi

TOOLCHAIN="$(ls -d "$NDK"/toolchains/llvm/prebuilt/* | head -n 1)"
CXX="${TOOLCHAIN}/bin/aarch64-linux-android31-clang++"
[ -x "$CXX" ] || { echo "[hwc] compiler not found: $CXX" >&2; exit 1; }

mkdir -p "$OUT_DIR"
OUT="${OUT_DIR}/hwcomposer.redroid.so"
echo "[hwc] NDK: $NDK"
"$CXX" -shared -fPIC -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
    -fvisibility=hidden \
    -I "${ROOT}/hwc_patch/include" -I "${ROOT}/hwc_patch" \
    "${ROOT}/hwc_patch/hwcomposer_redroid.cpp" \
    -llog -Wl,--gc-sections -Wl,--exclude-libs,ALL \
    -o "$OUT"
chmod 644 "$OUT"
echo "[hwc] built: $OUT"
ls -lh "$OUT"

# Sanity check: the module descriptor HMI must be exported.
NM="$(ls "${TOOLCHAIN}"/bin/llvm-nm 2>/dev/null || true)"
if [ -n "$NM" ]; then
    if "$NM" -D "$OUT" | grep -q " D HMI$"; then
        echo "[hwc] exported symbol HMI: OK"
    else
        echo "[hwc] ERROR: HMI symbol missing" >&2
        exit 1
    fi
    READELF="$(ls "${TOOLCHAIN}"/bin/llvm-readelf 2>/dev/null || true)"
    if [ -n "$READELF" ]; then
        echo "[hwc] dependencies:"
        "$READELF" -d "$OUT" | grep NEEDED || true
    fi
fi
