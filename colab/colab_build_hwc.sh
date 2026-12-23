#!/usr/bin/env bash
# -----------------------------------------------------------------------------
# colab_build_hwc.sh -- build hwcomposer.redroid.so in Google Colab (CPU runtime)
#
# The Redroid 12 HWC module is /vendor/lib64/hw/hwcomposer.redroid.so and is a
# closed-source prebuilt; the guide's "m -j8 hwcomposer.drm" against a full AOSP
# tree does NOT work.  Our replacement is a standalone HWC2 HAL module that
# only needs the Android NDK (about 700 MB, builds in a few seconds), so this
# script does NOT sync AOSP.
#
# How to use in Colab:
#   1. Upload the cloudphone-ultra folder to your Google Drive so that
#      MyDrive/cloudphone-ultra/colab/colab_build_hwc.sh exists.
#   2. In a Colab cell:
#        from google.colab import drive; drive.mount('/content/drive')
#        !bash /content/drive/MyDrive/cloudphone-ultra/colab/colab_build_hwc.sh
#   3. The resulting hwcomposer.redroid.so is copied back to Drive:
#        MyDrive/cloudphone-ultra/deploy/artifacts/hwcomposer.redroid.so
#        MyDrive/redroid_hwc_out/hwcomposer.redroid.so
#      Download it and place it in cloudphone-ultra/deploy/artifacts/ on the VPS
#      (or simply run scripts/build_hwc.sh directly on the ARM64 VPS).
#
# Note: the agent binary (cloudphone_agent) is built on the ARM64 VPS with
# scripts/build_agent.sh; it cannot run on Colab's x86_64 CPU runtime.
# -----------------------------------------------------------------------------
set -euo pipefail

NDK_VERSION="${NDK_VERSION:-r25b}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_SRC="${CLOUDPHONE_PROJECT_SRC:-$(cd "${SCRIPT_DIR}/.." && pwd)}"

echo "[colab] project source: ${PROJECT_SRC}"
if [ ! -f "${PROJECT_SRC}/hwc_patch/hwcomposer_redroid.cpp" ]; then
    echo "[colab] ERROR: hwc_patch/hwcomposer_redroid.cpp not found." >&2
    echo "        Upload cloudphone-ultra to Google Drive and run this script from there," >&2
    echo "        or set CLOUDPHONE_PROJECT_SRC=/path/to/cloudphone-ultra." >&2
    exit 1
fi

# Work on the local Colab disk (much faster than Drive FUSE).
WORK="/content/cloudphone-ultra"
rm -rf "$WORK"
mkdir -p "$WORK"
cp -r "${PROJECT_SRC}/hwc_patch" "${PROJECT_SRC}/scripts" "$WORK/"

# Dependencies (curl/unzip are usually present; install only what is missing).
if ! command -v curl >/dev/null 2>&1 || ! command -v unzip >/dev/null 2>&1; then
    apt-get update -qq
    apt-get install -y -qq curl unzip ca-certificates
fi

# Android NDK r25b (linux x86_64) -- the same toolchain the stock Redroid
# prebuilts were built with.
NDK="/content/android-ndk-${NDK_VERSION}"
if [ ! -x "${NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang++" ]; then
    ZIP="/content/android-ndk-${NDK_VERSION}-linux.zip"
    echo "[colab] downloading Android NDK ${NDK_VERSION} (~700 MB)..."
    curl -fL --retry 3 -o "$ZIP" \
        "https://dl.google.com/android/repository/android-ndk-${NDK_VERSION}-linux.zip"
    unzip -q -o "$ZIP" -d /content
    rm -f "$ZIP"
fi
export ANDROID_NDK_HOME="$NDK"

# Build with the project's regular NDK build script.
mkdir -p "${WORK}/deploy/artifacts"
bash "${WORK}/scripts/build_hwc.sh" "${WORK}/deploy/artifacts"

ARTIFACT="${WORK}/deploy/artifacts/hwcomposer.redroid.so"
[ -f "$ARTIFACT" ] || { echo "[colab] ERROR: build produced no artifact" >&2; exit 1; }

# Copy results to Google Drive if it is mounted.
if [ -d "/content/drive/MyDrive" ]; then
    OUT1="/content/drive/MyDrive/redroid_hwc_out"
    OUT2="/content/drive/MyDrive/cloudphone-ultra/deploy/artifacts"
    mkdir -p "$OUT1" "$OUT2"
    cp -f "$ARTIFACT" "${OUT1}/hwcomposer.redroid.so"
    cp -f "$ARTIFACT" "${OUT2}/hwcomposer.redroid.so"
    echo "[colab] copied to:"
    echo "  ${OUT1}/hwcomposer.redroid.so"
    echo "  ${OUT2}/hwcomposer.redroid.so"
else
    echo "[colab] Google Drive is not mounted; artifact kept at ${ARTIFACT}"
    echo "        (mount Drive with drive.mount('/content/drive') and re-run to copy it)"
fi
ls -lh "$ARTIFACT"
echo "[colab] DONE"
