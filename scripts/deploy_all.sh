#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GH_REPO="${GH_REPO:-kschen202115/cloudphone-ultra}"
RELEASE_TAG="${RELEASE_TAG:-latest}"
HWC_ARTIFACT="${ROOT}/deploy/artifacts/hwcomposer.redroid.so"

echo "== [1/6] 依赖检测与 libdatachannel 构建 =="
bash "${ROOT}/scripts/build_deps.sh"
command -v docker >/dev/null 2>&1 || { echo "missing docker" >&2; exit 1; }
docker compose version >/dev/null 2>&1 || { echo "missing docker compose" >&2; exit 1; }

echo "== [2/6] 编译 cloudphone_agent =="
bash "${ROOT}/scripts/build_agent.sh"

echo "== [3/6] 检查/下载 hwcomposer.redroid.so 与音频 HAL 产物 =="
mkdir -p "$(dirname "${HWC_ARTIFACT}")"
resolve_tag() {
  if [ -n "${TAG:-}" ]; then
    printf '%s' "${TAG}"
    return 0
  fi
  local api_url
  if [ "${RELEASE_TAG}" = "latest" ]; then
    api_url="https://api.github.com/repos/${GH_REPO}/releases/latest"
  else
    api_url="https://api.github.com/repos/${GH_REPO}/releases/tags/${RELEASE_TAG}"
  fi
  TAG="$(curl -fsSL "${api_url}" | grep -m1 '"tag_name"' | sed -E 's/.*"([^"]+)".*/\1/')"
  [ -n "${TAG}" ] || { echo "failed to resolve release tag from ${api_url}" >&2; return 1; }
  printf '%s' "${TAG}"
}

if [ ! -s "${HWC_ARTIFACT}" ]; then
  tag="$(resolve_tag)"
  curl -fsSL -o "${HWC_ARTIFACT}" "https://github.com/${GH_REPO}/releases/download/${tag}/hwcomposer.redroid.so"
  chmod 644 "${HWC_ARTIFACT}"
fi

for asset in audio.primary.wrap64.so audio.primary.wrap32.so audio.primary.stock.so.64 audio.primary.stock.so.32; do
  dst="${ROOT}/deploy/artifacts/${asset}"
  if [ ! -s "${dst}" ]; then
    tag="$(resolve_tag)"
    curl -fsSL -o "${dst}" "https://github.com/${GH_REPO}/releases/download/${tag}/${asset}" || true
    [ -s "${dst}" ] && chmod 644 "${dst}"
  fi
done

if [ ! -s "${ROOT}/deploy/artifacts/audio.primary.wrap64.so" ] && [ -x "${ROOT}/scripts/build_audio_hal.sh" ]; then
  bash "${ROOT}/scripts/build_audio_hal.sh" || true
fi

if [ ! -s "${ROOT}/deploy/artifacts/audio.primary.redroid.so" ] && [ -s "${ROOT}/deploy/artifacts/audio.primary.wrap64.so" ]; then
  cp "${ROOT}/deploy/artifacts/audio.primary.wrap64.so" "${ROOT}/deploy/artifacts/audio.primary.redroid.so"
  chmod 644 "${ROOT}/deploy/artifacts/audio.primary.redroid.so"
fi

set_adb_touch_mode() {
  local env_file="/etc/cloudphone/agent.env"
  [ -f "${env_file}" ] || return 0
  if grep -q "^CLOUDPHONE_ADB_TOUCH=" "${env_file}"; then
    sed -i "s/^CLOUDPHONE_ADB_TOUCH=.*/CLOUDPHONE_ADB_TOUCH=0/" "${env_file}"
  else
    echo "CLOUDPHONE_ADB_TOUCH=0" >> "${env_file}"
  fi
}

echo "== [4/6] 宿主机初始化与 systemd 安装 =="
bash "${ROOT}/deploy/optimize_host.sh"
set_adb_touch_mode

echo "== [5/6] 构建并启动 redroid1 + coturn（无 KVM） =="
COMPOSE_ARGS=(-f "${ROOT}/deploy/docker-compose.yml")
LIMITS_FILE=""
cleanup_limits_file() {
  if [ -n "${LIMITS_FILE}" ]; then
    rm -f "${LIMITS_FILE}"
  fi
}
trap cleanup_limits_file EXIT
if [ -n "${REDROID_CPUS:-}" ] || [ -n "${REDROID_MEM_LIMIT:-}" ] || [ -n "${COTURN_CPUS:-}" ] || [ -n "${COTURN_MEM_LIMIT:-}" ]; then
  LIMITS_FILE="$(mktemp /tmp/cloudphone-limits.XXXXXX.yml)"
  {
    echo "services:"
    if [ -n "${REDROID_CPUS:-}" ] || [ -n "${REDROID_MEM_LIMIT:-}" ]; then
      echo "  redroid1:"
      [ -n "${REDROID_CPUS:-}" ] && echo "    cpus: \"${REDROID_CPUS}\""
      [ -n "${REDROID_MEM_LIMIT:-}" ] && echo "    mem_limit: ${REDROID_MEM_LIMIT}"
    fi
    if [ -n "${COTURN_CPUS:-}" ] || [ -n "${COTURN_MEM_LIMIT:-}" ]; then
      echo "  coturn:"
      [ -n "${COTURN_CPUS:-}" ] && echo "    cpus: \"${COTURN_CPUS}\""
      [ -n "${COTURN_MEM_LIMIT:-}" ] && echo "    mem_limit: ${COTURN_MEM_LIMIT}"
    fi
  } > "${LIMITS_FILE}"
  COMPOSE_ARGS+=(-f "${LIMITS_FILE}")
  echo "[limits] redroid1(cpus=${REDROID_CPUS:-unlimited}, mem=${REDROID_MEM_LIMIT:-unlimited}) coturn(cpus=${COTURN_CPUS:-unlimited}, mem=${COTURN_MEM_LIMIT:-unlimited})"
else
  echo "[limits] redroid1 & coturn: CPU/memory unlimited (default)"
fi
(cd "${ROOT}/deploy" && docker compose "${COMPOSE_ARGS[@]}" up -d --build)

echo "== [6/6] 等待 Android 启动、二次优化与关闭触摸调试 =="
boot=""
for _ in $(seq 1 40); do
  boot="$(docker exec redroid1 getprop sys.boot_completed 2>/dev/null || true)"
  [ "${boot}" = "1" ] && break
  sleep 3
done
echo "sys.boot_completed=${boot:-0}"
bash "${ROOT}/deploy/optimize_host.sh"
set_adb_touch_mode
systemctl restart cloudphone-agent.service || true

if command -v adb >/dev/null 2>&1; then
  adb connect 127.0.0.1:5555 >/dev/null 2>&1 || true
  adb -s 127.0.0.1:5555 wait-for-device >/dev/null 2>&1 || true
  adb -s 127.0.0.1:5555 shell "settings put system pointer_location 0 && settings put system show_touches 0" >/dev/null 2>&1 || true
fi

docker ps --format "table {{.Names}}\t{{.Status}}"
systemctl status cloudphone-agent.service --no-pager --lines=10 || true
curl -s http://127.0.0.1:8080/healthz || true
echo
