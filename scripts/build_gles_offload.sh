#!/usr/bin/env bash
# Build Remote OpenGL ES 2.0/3.0 -> Browser WebGL2 driver shims (64-bit & 32-bit)
# using the Android NDK (API 31). Zero AOSP tree dependency.
#
# Outputs (in OUT_DIR, default deploy/artifacts):
#   libcloudphone_gles_core64.so / libcloudphone_gles_core32.so
#   libEGL_cloudphone64.so       / libEGL_cloudphone32.so
#   libGLESv2_cloudphone64.so    / libGLESv2_cloudphone32.so
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${1:-${ROOT}/deploy/artifacts}"
NDK_VERSION="${NDK_VERSION:-r25b}"

find_ndk() {
    local c
    for c in "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" \
             "/opt/android-ndk-${NDK_VERSION}" "${HOME}/android-ndk-${NDK_VERSION}" \
             "/opt/cloudphone/src/android-ndk-${NDK_VERSION}" \
             "/content/android-ndk-${NDK_VERSION}"; do
        if [ -n "$c" ] && [ -d "$c/toolchains/llvm/prebuilt" ]; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

NDK="$(find_ndk || true)"
[ -n "$NDK" ] || { echo "[gles-offload] ANDROID_NDK_HOME not found" >&2; exit 1; }

TOOLCHAIN="$(ls -d "$NDK"/toolchains/llvm/prebuilt/* | head -n 1)"
CXX64="${TOOLCHAIN}/bin/aarch64-linux-android31-clang++"
CXX32="${TOOLCHAIN}/bin/armv7a-linux-androideabi31-clang++"
NM="$(ls "${TOOLCHAIN}"/bin/llvm-nm 2>/dev/null || true)"
[ -x "$CXX64" ] || { echo "[gles-offload] compiler not found: $CXX64" >&2; exit 1; }

mkdir -p "$OUT_DIR"

build_arch() {
    local bits="$1"
    local cxx="$2"
    local tmp_dir="/tmp/cp_gles_build_${bits}"
    rm -rf "$tmp_dir"
    mkdir -p "$tmp_dir"

    local flags=(-shared -fPIC -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter
                 -fvisibility=hidden -static-libstdc++ -I "${ROOT}/gles_offload")
    local api_flags=(
        '-DKHRONOS_APICALL=__attribute__((visibility("default")))'
        '-DEGLAPI=__attribute__((visibility("default")))'
        '-DGL_APICALL=__attribute__((visibility("default")))'
    )

    echo "[gles-offload] building ${bits}-bit core + EGL + GLESv2 shims..."
    "$cxx" "${flags[@]}" \
        -Wl,-soname,libcloudphone_gles_core.so \
        "${ROOT}/gles_offload/gles_core.cpp" \
        -llog -ldl -Wl,--gc-sections -Wl,--exclude-libs,ALL \
        -o "${tmp_dir}/libcloudphone_gles_core.so"

    "$cxx" "${flags[@]}" "${api_flags[@]}" \
        "${ROOT}/gles_offload/egl_shim.cpp" \
        -L "${tmp_dir}" -lcloudphone_gles_core \
        -llog -ldl -Wl,--gc-sections -Wl,--exclude-libs,ALL \
        -o "${OUT_DIR}/libEGL_cloudphone${bits}.so"

    "$cxx" "${flags[@]}" "${api_flags[@]}" \
        "${ROOT}/gles_offload/gles2_shim.cpp" \
        -L "${tmp_dir}" -lcloudphone_gles_core \
        -llog -ldl -Wl,--gc-sections -Wl,--exclude-libs,ALL \
        -o "${OUT_DIR}/libGLESv2_cloudphone${bits}.so"

    cp -f "${tmp_dir}/libcloudphone_gles_core.so" "${OUT_DIR}/libcloudphone_gles_core${bits}.so"
    chmod 644 "${OUT_DIR}/libcloudphone_gles_core${bits}.so" \
              "${OUT_DIR}/libEGL_cloudphone${bits}.so" \
              "${OUT_DIR}/libGLESv2_cloudphone${bits}.so"

    if [ -n "$NM" ]; then
        "$NM" -D "${OUT_DIR}/libEGL_cloudphone${bits}.so" | grep -q " T eglSwapBuffers$" \
            || { echo "[gles-offload] ERROR: eglSwapBuffers missing (${bits}-bit)" >&2; exit 1; }
        "$NM" -D "${OUT_DIR}/libGLESv2_cloudphone${bits}.so" | grep -q " T glDrawElements$" \
            || { echo "[gles-offload] ERROR: glDrawElements missing (${bits}-bit)" >&2; exit 1; }
        echo "[gles-offload] ${bits}-bit symbol check: OK"
    fi
    rm -rf "$tmp_dir"
}

build_arch 64 "$CXX64"
if [ -x "$CXX32" ]; then
    build_arch 32 "$CXX32"
fi
ls -lh "${OUT_DIR}"/lib*cloudphone*.so
