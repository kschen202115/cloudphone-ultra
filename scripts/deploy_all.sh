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

  if [ "${INSTALL_MICROG_VIA:-1}" = "1" ]; then
    ADB_DEV="127.0.0.1:5555"
    APK_DIR="${MICROG_CACHE_DIR:-/tmp/cloudphone-apks}"
    mkdir -p "${APK_DIR}"

    # 1) microG GmsCore + Companion (从 GitHub Releases 自动拉取，支持缓存复用)
    MICROG_TAG="${MICROG_TAG:-latest}"
    if [ "${MICROG_TAG}" = "latest" ]; then
      MICROG_RELEASE_JSON="$(curl -fsSL --max-time 30 -H 'Accept: application/vnd.github+json' 'https://api.github.com/repos/microg/GmsCore/releases/latest' || true)"
    else
      MICROG_RELEASE_JSON="$(curl -fsSL --max-time 30 -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/microg/GmsCore/releases/tags/${MICROG_TAG}" || true)"
    fi
    GMS_URL="$(printf '%s' "${MICROG_RELEASE_JSON}" | grep -Eo 'https://[^"]*/com\.google\.android\.gms-[0-9]+\.apk' | head -n1 || true)"
    VENDING_URL="$(printf '%s' "${MICROG_RELEASE_JSON}" | grep -Eo 'https://[^"]*/com\.android\.vending-[0-9]+\.apk' | head -n1 || true)"

    if [ -n "${GMS_URL}" ] && [ ! -s "${APK_DIR}/microg-gms.apk" ]; then
      curl -fsSL --max-time 120 -o "${APK_DIR}/microg-gms.apk" "${GMS_URL}" || true
    fi
    if [ -n "${VENDING_URL}" ] && [ ! -s "${APK_DIR}/microg-vending.apk" ]; then
      curl -fsSL --max-time 120 -o "${APK_DIR}/microg-vending.apk" "${VENDING_URL}" || true
    fi
    for apk in "${APK_DIR}/microg-gms.apk" "${APK_DIR}/microg-vending.apk"; do
      if [ -s "${apk}" ]; then
        adb -s "${ADB_DEV}" install -r -d "${apk}" >/dev/null 2>&1 || true
      fi
    done

    # 2) Via 浏览器 (mark.via)：优先使用 VIA_APK_PATH / 本地缓存，否则使用默认直链
    VIA_APK="${VIA_APK_PATH:-${APK_DIR}/via.apk}"
    VIA_URL="${VIA_APK_URL:-https://res.viayoo.com/v1/via-release-cn.apk}"
    if [ ! -s "${VIA_APK}" ] && [ -n "${VIA_URL}" ]; then
      curl -fsSL --max-time 120 -o "${VIA_APK}" "${VIA_URL}" || true
    fi
    if [ -s "${VIA_APK}" ]; then
      adb -s "${ADB_DEV}" install -r -d "${VIA_APK}" >/dev/null 2>&1 || true
    fi

    # 3) 模拟定位软件 (gps-locator / com.gpsupdater.app)：优先复用缓存/本地 APK，否则从 GitHub Releases 自动拉取
    GPS_LOCATOR_APK="${GPS_LOCATOR_APK_PATH:-${APK_DIR}/gps-locator.apk}"
    if [ ! -s "${GPS_LOCATOR_APK}" ]; then
      if [ -n "${GPS_LOCATOR_APK_URL:-}" ]; then
        curl -fsSL --max-time 120 -o "${GPS_LOCATOR_APK}" "${GPS_LOCATOR_APK_URL}" || true
      else
        GPS_LOCATOR_TAG="${GPS_LOCATOR_TAG:-latest}"
        if [ "${GPS_LOCATOR_TAG}" = "latest" ]; then
          GPS_LOCATOR_JSON="$(curl -fsSL --max-time 30 -H 'Accept: application/vnd.github+json' 'https://api.github.com/repos/0xfnzero/gps-locator/releases/latest' || true)"
        else
          GPS_LOCATOR_JSON="$(curl -fsSL --max-time 30 -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/0xfnzero/gps-locator/releases/tags/${GPS_LOCATOR_TAG}" || true)"
        fi
        GPS_LOCATOR_URL="$(printf '%s' "${GPS_LOCATOR_JSON}" | grep -Eo 'https://[^"]*/gps-locator-[^"]+\.apk' | head -n1 || true)"
        if [ -n "${GPS_LOCATOR_URL}" ]; then
          curl -fsSL --max-time 120 -o "${GPS_LOCATOR_APK}" "${GPS_LOCATOR_URL}" || true
        fi
      fi
    fi
    if [ -s "${GPS_LOCATOR_APK}" ]; then
      adb -s "${ADB_DEV}" install -r -d "${GPS_LOCATOR_APK}" >/dev/null 2>&1 || true
    fi

    # 4) 授予基础位置权限与 mock_location（若已安装）
    for pkg in com.google.android.gms mark.via com.gpsupdater.app; do
      if adb -s "${ADB_DEV}" shell pm list packages "${pkg}" 2>/dev/null | grep -q "package:${pkg}"; then
        adb -s "${ADB_DEV}" shell pm grant "${pkg}" android.permission.ACCESS_FINE_LOCATION >/dev/null 2>&1 || true
        adb -s "${ADB_DEV}" shell pm grant "${pkg}" android.permission.ACCESS_COARSE_LOCATION >/dev/null 2>&1 || true
      fi
    done
    if adb -s "${ADB_DEV}" shell pm list packages com.gpsupdater.app 2>/dev/null | grep -q 'package:com.gpsupdater.app'; then
      adb -s "${ADB_DEV}" shell appops set com.gpsupdater.app android:mock_location allow >/dev/null 2>&1 || true
      adb -s "${ADB_DEV}" shell settings put secure mock_location 1 >/dev/null 2>&1 || true
    fi

    # 5) 设置 Via 为默认浏览器（Android 12 / role + 兼容回退）
    if adb -s "${ADB_DEV}" shell pm list packages mark.via 2>/dev/null | grep -q 'package:mark.via'; then
      adb -s "${ADB_DEV}" shell cmd role add-role-holder --user 0 android.app.role.BROWSER mark.via 0 >/dev/null 2>&1 || \
        adb -s "${ADB_DEV}" shell cmd role add-role-holder android.app.role.BROWSER mark.via >/dev/null 2>&1 || true
      adb -s "${ADB_DEV}" shell pm set-default-browser mark.via >/dev/null 2>&1 || true
      echo "default browser check: $(adb -s "${ADB_DEV}" shell cmd role get-role-holders android.app.role.BROWSER 2>/dev/null | tr -d '\r')"
    else
      echo "WARN: mark.via not installed; skip setting default browser (set VIA_APK_URL or VIA_APK_PATH to auto-install)" >&2
    fi
  fi
fi

docker ps --format "table {{.Names}}\t{{.Status}}"
systemctl status cloudphone-agent.service --no-pager --lines=10 || true
curl -s http://127.0.0.1:8080/healthz || true
echo
