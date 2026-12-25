#!/usr/bin/env bash
# Build and install libdatachannel v0.21.2 (with media support: H264 RTP
# packetizer, RTCP SR/NACK/PLI) on Debian/Ubuntu ARM64.
#
# Run as root on the VPS:  sudo bash scripts/build_deps.sh
set -euo pipefail

VERSION="${LIBDATACHANNEL_VERSION:-v0.21.2}"
SRC_DIR="${LIBDATACHANNEL_SRC:-/opt/cloudphone/src/libdatachannel}"
BUILD_DIR="${SRC_DIR}/build"

need_pkgs=0
command -v git >/dev/null 2>&1 || need_pkgs=1
command -v cmake >/dev/null 2>&1 || need_pkgs=1
command -v g++ >/dev/null 2>&1 || need_pkgs=1
command -v pkg-config >/dev/null 2>&1 || need_pkgs=1
if command -v pkg-config >/dev/null 2>&1 && ! pkg-config --exists x264; then need_pkgs=1; fi
if command -v pkg-config >/dev/null 2>&1 && ! pkg-config --exists opus; then need_pkgs=1; fi
[ -f /usr/include/openssl/ssl.h ] || need_pkgs=1

if [ "$need_pkgs" = "1" ]; then
    if command -v apt-get >/dev/null 2>&1 && [ "$(id -u)" -eq 0 ]; then
        echo "[deps] installing build dependencies (build-essential cmake pkg-config libssl-dev libx264-dev libopus-dev git)..."
        export DEBIAN_FRONTEND=noninteractive
        apt-get update -qq
        apt-get install -y -qq build-essential cmake pkg-config libssl-dev libx264-dev libopus-dev git ca-certificates
    else
        echo "[deps] missing build tools; install build-essential cmake pkg-config libssl-dev libx264-dev libopus-dev git and re-run as root" >&2
        exit 1
    fi
fi

if [ -f /usr/local/lib/cmake/LibDataChannel/LibDataChannelConfig.cmake ] || \
   [ -f /usr/lib/cmake/LibDataChannel/LibDataChannelConfig.cmake ] || \
   [ -f /usr/local/lib/aarch64-linux-gnu/cmake/LibDataChannel/LibDataChannelConfig.cmake ] || \
   [ -f /usr/lib/aarch64-linux-gnu/cmake/LibDataChannel/LibDataChannelConfig.cmake ]; then
    echo "[deps] libdatachannel already installed"
    exit 0
fi

if [ ! -d "${SRC_DIR}/.git" ]; then
    mkdir -p "$(dirname "${SRC_DIR}")"
    rm -rf "${SRC_DIR}"
    git clone --depth 1 --branch "${VERSION}" --recurse-submodules --shallow-submodules \
        https://github.com/paullouisageneau/libdatachannel.git "${SRC_DIR}"
fi

CMAKE_EXTRA=()
# libdatachannel v0.21.2's bundled subprojects use old cmake_minimum_required
# values that CMake 4.x rejects without this compatibility switch.
if cmake --version | head -n1 | grep -qE 'cmake version ([4-9]|[1-9][0-9])\.'; then
    CMAKE_EXTRA+=(-DCMAKE_POLICY_VERSION_MINIMUM=3.5)
fi

cmake -S "${SRC_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DNO_EXAMPLES=ON \
    -DNO_TESTS=ON \
    -DNO_WEBSOCKET=ON \
    -DUSE_NICE=OFF \
    -DUSE_GNUTLS=OFF \
    -DUSE_MBEDTLS=OFF \
    -DBUILD_SHARED_LIBS=ON \
    "${CMAKE_EXTRA[@]}"
cmake --build "${BUILD_DIR}" -j"$(nproc)"
cmake --install "${BUILD_DIR}"
ldconfig
echo "[deps] libdatachannel ${VERSION} installed"
