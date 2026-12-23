#!/usr/bin/env bash
# Build the single-binary native agent on Debian/Ubuntu ARM64.
# Usage: scripts/build_agent.sh [output_dir]   (default: deploy/artifacts)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${1:-${ROOT}/deploy/artifacts}"
BUILD_DIR="${ROOT}/agent/build"

"${ROOT}/scripts/build_deps.sh"

cmake -S "${ROOT}/agent" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}" -j"$(nproc)"

mkdir -p "${OUT_DIR}"
cp -f "${BUILD_DIR}/cloudphone_agent" "${OUT_DIR}/cloudphone_agent"
chmod 755 "${OUT_DIR}/cloudphone_agent"
echo "[agent] built ${OUT_DIR}/cloudphone_agent"
ls -lh "${OUT_DIR}/cloudphone_agent"
