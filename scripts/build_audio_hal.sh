#!/usr/bin/env bash
# Build the custom Redroid audio HAL tap module (audio.primary.redroid.so)
# with the Android NDK (API 31, arm64-v8a).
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
[ -n "$NDK" ] || { echo "[audio-hal] ANDROID_NDK_HOME not found" >&2; exit 1; }

TOOLCHAIN="$(ls -d "$NDK"/toolchains/llvm/prebuilt/* | head -n 1)"
CXX="${TOOLCHAIN}/bin/aarch64-linux-android31-clang++"
[ -x "$CXX" ] || { echo "[audio-hal] compiler not found: $CXX" >&2; exit 1; }

mkdir -p "$OUT_DIR"
OUT="${OUT_DIR}/audio.primary.redroid.so"
"$CXX" -shared -fPIC -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
    -fvisibility=hidden \
    -I "${ROOT}/audio_patch" \
    "${ROOT}/audio_patch/audio_primary_redroid.cpp" \
    -llog -Wl,--gc-sections -Wl,--exclude-libs,ALL \
    -o "$OUT"
chmod 644 "$OUT"
echo "[audio-hal] built: $OUT"
