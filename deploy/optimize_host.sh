#!/usr/bin/env bash
# -----------------------------------------------------------------------------
# optimize_host.sh -- prepare a 2-core ARM64 Debian/Ubuntu VPS for cloudphone-ultra
#
#   * loads binder_linux + uinput + zram (idempotent, persists across reboots)
#   * fixes /dev/binder* permissions (Redroid needs binderfs OR 0666 binder nodes)
#   * enables LZ4 zram swap
#   * installs the agent binary + systemd service + udev rules
#   * trims Android animations / unused packages once Redroid has booted
#
# Run as root BEFORE `docker compose up -d --build`, then re-run once Redroid
# has booted (second run trims Android animations via adb):
#   sudo bash deploy/optimize_host.sh
#   (cd deploy && sudo docker compose up -d --build)
#   sudo bash deploy/optimize_host.sh
# -----------------------------------------------------------------------------
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "run as root: sudo bash $0" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
DATA_DIR="${SCRIPT_DIR}/data/redroid1"
TURN_TEMPLATE="${SCRIPT_DIR}/turnserver.conf"
TURN_CONF="/etc/cloudphone/turnserver.conf"

read_env_val() {
    local file="$1" key="$2"
    [ -f "${file}" ] || return 0
    grep -E "^${key}=" "${file}" | tail -n1 | cut -d= -f2- || true
}

mkdir -p /opt/cloudphone /etc/cloudphone

# Resolve TURN credentials and IPs: env overrides > existing /etc/cloudphone/turnserver.conf
# > existing /etc/cloudphone/agent.env > non-placeholder repo turnserver.conf > auto-detect/generate.
EXISTING_TURN_USER=""
EXISTING_TURN_PASS=""
EXISTING_EXT_IP=""
EXISTING_RELAY_IP=""
for src in "${TURN_CONF}" "${TURN_TEMPLATE}"; do
    if [ -f "${src}" ]; then
        u="$(sed -n 's/^user=\([^:]*\):.*/\1/p' "${src}" | head -n1 || true)"
        p="$(sed -n 's/^user=[^:]*:\(.*\)/\1/p' "${src}" | head -n1 || true)"
        e="$(sed -n 's/^external-ip=\(.*\)/\1/p' "${src}" | head -n1 || true)"
        r="$(sed -n 's/^relay-ip=\(.*\)/\1/p' "${src}" | head -n1 || true)"
        [ -z "${EXISTING_TURN_USER}" ] && [ -n "${u}" ] && EXISTING_TURN_USER="${u}"
        if [ -z "${EXISTING_TURN_PASS}" ] && [ -n "${p}" ] && [ "${p}" != "CHANGE_ME_STRONG_PASSWORD" ]; then
            EXISTING_TURN_PASS="${p}"
        fi
        if [ -z "${EXISTING_EXT_IP}" ] && [ -n "${e}" ] && ! printf '%s' "${e}" | grep -q 'YOUR_'; then
            EXISTING_EXT_IP="${e}"
        fi
        if [ -z "${EXISTING_RELAY_IP}" ] && [ -n "${r}" ] && ! printf '%s' "${r}" | grep -q 'YOUR_'; then
            EXISTING_RELAY_IP="${r}"
        fi
    fi
done
if [ -f /etc/cloudphone/agent.env ]; then
    [ -z "${EXISTING_TURN_USER}" ] && EXISTING_TURN_USER="$(read_env_val /etc/cloudphone/agent.env CLOUDPHONE_TURN_USER)"
    [ -z "${EXISTING_TURN_PASS}" ] && EXISTING_TURN_PASS="$(read_env_val /etc/cloudphone/agent.env CLOUDPHONE_TURN_PASS)"
fi

TURN_USER="${CLOUDPHONE_TURN_USER:-${EXISTING_TURN_USER:-webrtcuser}}"
TURN_PASS="${CLOUDPHONE_TURN_PASS:-${EXISTING_TURN_PASS:-}}"
TURN_PASS_GENERATED=0
if [ -z "${TURN_PASS}" ]; then
    if command -v openssl >/dev/null 2>&1; then
        TURN_PASS="$(openssl rand -base64 24 | tr -dc 'A-Za-z0-9' | head -c 20)"
    else
        TURN_PASS="$(tr -dc 'A-Za-z0-9' </dev/urandom | head -c 20 || true)"
    fi
    TURN_PASS_GENERATED=1
fi

PRIVATE_IP="${CLOUDPHONE_PRIVATE_IP:-${EXISTING_RELAY_IP:-}}"
if [ -z "${PRIVATE_IP}" ]; then
    PRIVATE_IP="$(ip route get 1.1.1.1 2>/dev/null | sed -n 's/.*src \([0-9.]*\).*/\1/p' | head -n1 || true)"
    [ -z "${PRIVATE_IP}" ] && PRIVATE_IP="$(hostname -I 2>/dev/null | awk '{print $1}' || true)"
    PRIVATE_IP="${PRIVATE_IP:-127.0.0.1}"
fi
PUBLIC_IP="${CLOUDPHONE_PUBLIC_IP:-}"
if [ -z "${PUBLIC_IP}" ] && [ -n "${EXISTING_EXT_IP}" ]; then
    PUBLIC_IP="${EXISTING_EXT_IP%%/*}"
fi
if [ -z "${PUBLIC_IP}" ]; then
    PUBLIC_IP="$(curl -fsS --max-time 5 https://api.ipify.org 2>/dev/null || curl -fsS --max-time 5 https://ifconfig.me 2>/dev/null || true)"
    PUBLIC_IP="${PUBLIC_IP:-${PRIVATE_IP}}"
fi
if [ "${PUBLIC_IP}" != "${PRIVATE_IP}" ]; then
    TURN_EXT_IP="${PUBLIC_IP}/${PRIVATE_IP}"
else
    TURN_EXT_IP="${PUBLIC_IP}"
fi

cat >"${TURN_CONF}" <<EOF
listening-port=3478
fingerprint
lt-cred-mech
user=${TURN_USER}:${TURN_PASS}
realm=cloudphone.local
external-ip=${TURN_EXT_IP}
relay-ip=${PRIVATE_IP}
min-port=49152
max-port=49200
no-multicast-peers
no-cli
no-tls
no-dtls
log-file=stdout
EOF
chmod 644 "${TURN_CONF}"
echo "configured ${TURN_CONF} (external-ip=${TURN_EXT_IP}, relay-ip=${PRIVATE_IP}, user=${TURN_USER})"
if [ "${TURN_PASS_GENERATED}" = "1" ]; then
    echo "GENERATED TURN PASSWORD (save this for browser login): ${TURN_PASS}"
fi

echo "== [1/7] kernel modules (binder_linux, uinput, zram) =="
cat >/etc/modprobe.d/cloudphone-binder.conf <<'EOF'
options binder_linux devices="binder,hwbinder,vndbinder"
EOF
cat >/etc/modules-load.d/cloudphone.conf <<'EOF'
binder_linux
uinput
zram
EOF
modprobe binder_linux devices="binder,hwbinder,vndbinder" 2>/dev/null || true
modprobe uinput 2>/dev/null || true
modprobe zram 2>/dev/null || true
for dev in /dev/binder /dev/hwbinder /dev/vndbinder /dev/uinput; do
    [ -e "$dev" ] && chmod 666 "$dev" || true
done

cat >/etc/udev/rules.d/99-cloudphone.rules <<'EOF'
KERNEL=="binder", MODE="0666"
KERNEL=="hwbinder", MODE="0666"
KERNEL=="vndbinder", MODE="0666"
KERNEL=="uinput", MODE="0666"
KERNEL=="event*", ATTRS{name}=="redroid-virtual-touch", MODE="0666", GROUP="1004"
EOF
if command -v udevadm >/dev/null 2>&1; then
    udevadm control --reload-rules 2>/dev/null || true
    udevadm trigger --subsystem-match=misc 2>/dev/null || true
    udevadm trigger --subsystem-match=input 2>/dev/null || true
fi

echo "== [2/7] zram swap (LZ4, 2G, persistent via systemd) =="
cat >/usr/local/sbin/cloudphone-zram-setup.sh <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
modprobe zram 2>/dev/null || true
if [ ! -e /sys/block/zram0 ]; then
    echo "WARN: /sys/block/zram0 missing (zram module not loaded)" >&2
    exit 0
fi
if swapon --show=NAME --noheadings 2>/dev/null | grep -q '^/dev/zram0$'; then
    exit 0
fi
if [ "$(cat /sys/block/zram0/disksize 2>/dev/null || echo 0)" != "0" ]; then
    echo 1 >/sys/block/zram0/reset 2>/dev/null || true
fi
(echo lz4 >/sys/block/zram0/comp_algorithm 2>/dev/null) || \
    (echo lz4hc >/sys/block/zram0/comp_algorithm 2>/dev/null) || true
echo 2G >/sys/block/zram0/disksize
mkswap /dev/zram0 >/dev/null
swapon -p 100 /dev/zram0
EOF
chmod 755 /usr/local/sbin/cloudphone-zram-setup.sh
cat >/etc/systemd/system/cloudphone-zram.service <<'EOF'
[Unit]
Description=Configure LZ4 zram0 swap for cloudphone-ultra
DefaultDependencies=no
After=systemd-modules-load.service local-fs.target
Before=docker.service cloudphone-agent.service

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/cloudphone-zram-setup.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload 2>/dev/null || true
systemctl enable cloudphone-zram.service >/dev/null 2>&1 || true
/usr/local/sbin/cloudphone-zram-setup.sh
if swapon --show=NAME --noheadings 2>/dev/null | grep -q '^/dev/zram0$'; then
    echo "zram0 active: $(cat /sys/block/zram0/comp_algorithm 2>/dev/null | tr -d '[]' | head -n1)"
fi
cat >/etc/sysctl.d/99-cloudphone.conf <<'EOF'
vm.swappiness=100
vm.page-cluster=0
EOF
sysctl -q -p /etc/sysctl.d/99-cloudphone.conf 2>/dev/null || true

echo "== [3/7] install agent binary + frontend =="
mkdir -p /opt/cloudphone /etc/cloudphone
if [ -f "${SCRIPT_DIR}/artifacts/cloudphone_agent" ]; then
    install -m 755 "${SCRIPT_DIR}/artifacts/cloudphone_agent" /usr/local/bin/cloudphone_agent
    echo "installed /usr/local/bin/cloudphone_agent"
else
    echo "WARN: ${SCRIPT_DIR}/artifacts/cloudphone_agent not found (run scripts/build_agent.sh first)" >&2
fi
if [ -f "${SCRIPT_DIR}/index.html" ]; then
    install -m 644 "${SCRIPT_DIR}/index.html" /opt/cloudphone/index.html
fi

echo "== [4/7] agent environment + pre-created shared memory =="
# The HWC inside Redroid runs as Android's system uid and /data/local/tmp is
# 0771 shell:shell, so it cannot create files there itself.  Pre-create the
# shared-memory file as 0666 BEFORE the container boots; both HWC and agent
# open this existing file (agent also binds the notify socket in this dir).
install -d -m 0755 "${DATA_DIR}/local/tmp"
SHM_FILE="${DATA_DIR}/local/tmp/hwc_fb.shm"
COMPOSE_ENV="${SCRIPT_DIR}/.env"
EXISTING_W="$(read_env_val "${COMPOSE_ENV}" REDROID_WIDTH)"
EXISTING_H="$(read_env_val "${COMPOSE_ENV}" REDROID_HEIGHT)"
EXISTING_DPI="$(read_env_val "${COMPOSE_ENV}" REDROID_DPI)"
EXISTING_FPS="$(read_env_val "${COMPOSE_ENV}" REDROID_FPS)"
EXISTING_BITRATE=""
if [ -f /etc/cloudphone/agent.env ]; then
    [ -z "${EXISTING_W}" ] && EXISTING_W="$(read_env_val /etc/cloudphone/agent.env CLOUDPHONE_WIDTH)"
    [ -z "${EXISTING_H}" ] && EXISTING_H="$(read_env_val /etc/cloudphone/agent.env CLOUDPHONE_HEIGHT)"
    [ -z "${EXISTING_FPS}" ] && EXISTING_FPS="$(read_env_val /etc/cloudphone/agent.env CLOUDPHONE_FPS)"
    EXISTING_BITRATE="$(read_env_val /etc/cloudphone/agent.env CLOUDPHONE_BITRATE)"
fi
REDROID_W="${REDROID_WIDTH:-${EXISTING_W:-720}}"
REDROID_H="${REDROID_HEIGHT:-${EXISTING_H:-1280}}"
REDROID_D="${REDROID_DPI:-${EXISTING_DPI:-240}}"
REDROID_F="${REDROID_FPS:-${EXISTING_FPS:-25}}"
cat >"${COMPOSE_ENV}" <<EOF
REDROID_WIDTH=${REDROID_W}
REDROID_HEIGHT=${REDROID_H}
REDROID_DPI=${REDROID_D}
REDROID_FPS=${REDROID_F}
EOF
chmod 644 "${COMPOSE_ENV}"
echo "synced ${COMPOSE_ENV} (${REDROID_W}x${REDROID_H}@${REDROID_F}fps, dpi=${REDROID_D})"
SHM_SIZE=$((64 + REDROID_W * REDROID_H * 3 / 2))
if [ ! -e "${SHM_FILE}" ]; then
    truncate -s "${SHM_SIZE}" "${SHM_FILE}"
fi
if [ "$(stat -c %s "${SHM_FILE}" 2>/dev/null || echo 0)" -lt "${SHM_SIZE}" ]; then
    truncate -s "${SHM_SIZE}" "${SHM_FILE}"
fi
chmod 666 "${SHM_FILE}"
echo "pre-created ${SHM_FILE} ($(stat -c %s "${SHM_FILE}") bytes, mode 666)"

LAYER_SHM_FILE="${DATA_DIR}/local/tmp/hwc_layers.shm"
LAYER_SLOT_SIZE=$(( ((262144 + REDROID_W * REDROID_H * 16 + 63) / 64) * 64 ))
LAYER_SHM_SIZE=$(( 4096 + 4 * LAYER_SLOT_SIZE ))
if [ ! -e "${LAYER_SHM_FILE}" ] || [ "$(stat -c %s "${LAYER_SHM_FILE}" 2>/dev/null || echo 0)" -lt "${LAYER_SHM_SIZE}" ]; then
    truncate -s "${LAYER_SHM_SIZE}" "${LAYER_SHM_FILE}"
fi
chmod 666 "${LAYER_SHM_FILE}"
echo "pre-created ${LAYER_SHM_FILE} ($(stat -c %s "${LAYER_SHM_FILE}") bytes, mode 666)"

cat >/etc/cloudphone/agent.env <<EOF
CLOUDPHONE_SHM=${DATA_DIR}/local/tmp/hwc_fb.shm
CLOUDPHONE_SOCK=${DATA_DIR}/local/tmp/hwc_notify.sock
CLOUDPHONE_LAYER_SHM=${DATA_DIR}/local/tmp/hwc_layers.shm
CLOUDPHONE_GLES_SOCK=${DATA_DIR}/local/tmp/gles_offload.sock
CLOUDPHONE_AUDIO_SOCK=${DATA_DIR}/local/tmp/audio_pcm.sock
CLOUDPHONE_WIDTH=${REDROID_W}
CLOUDPHONE_HEIGHT=${REDROID_H}
CLOUDPHONE_LISTEN=127.0.0.1
CLOUDPHONE_PORT=8081
CLOUDPHONE_INDEX=/opt/cloudphone/index.html
CLOUDPHONE_STUN=stun:stun.l.google.com:19302
CLOUDPHONE_TURN_HOST=127.0.0.1
CLOUDPHONE_TURN_PORT=3478
CLOUDPHONE_TURN_USER=${TURN_USER}
CLOUDPHONE_TURN_PASS=${TURN_PASS}
CLOUDPHONE_FPS=${CLOUDPHONE_FPS:-${REDROID_F}}
CLOUDPHONE_BITRATE=${CLOUDPHONE_BITRATE:-${EXISTING_BITRATE:-1400}}
CLOUDPHONE_LOG_LEVEL=1
EOF
chmod 600 /etc/cloudphone/agent.env

echo "== [5/7] systemd service =="
if [ -f "${SCRIPT_DIR}/cloudphone-agent.service" ]; then
    install -m 644 "${SCRIPT_DIR}/cloudphone-agent.service" /etc/systemd/system/cloudphone-agent.service
    systemctl daemon-reload
    systemctl enable cloudphone-agent.service >/dev/null 2>&1 || true
    if [ -x /usr/local/bin/cloudphone_agent ]; then
        systemctl restart cloudphone-agent.service
        sleep 1
        systemctl --no-pager --lines=0 status cloudphone-agent.service || true
    fi
fi

echo "== [5.5/7] HTTPS reverse proxy on :8080 -> 127.0.0.1:8081 (enables WebGPU over public IP) =="
if [ -f /etc/cloudphone/agent.env ]; then
    sed -i '/^CLOUDPHONE_LISTEN=/d; /^CLOUDPHONE_PORT=/d' /etc/cloudphone/agent.env
    printf 'CLOUDPHONE_LISTEN=127.0.0.1\nCLOUDPHONE_PORT=8081\n' >> /etc/cloudphone/agent.env
    systemctl restart cloudphone-agent.service || true
fi
TLS_CERT="/etc/cloudphone/tls.crt"
TLS_KEY="/etc/cloudphone/tls.key"
if [ ! -f "${TLS_CERT}" ] || [ ! -f "${TLS_KEY}" ]; then
    if command -v openssl >/dev/null 2>&1; then
        openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
            -keyout "${TLS_KEY}" -out "${TLS_CERT}" \
            -subj "/CN=${PUBLIC_IP}" \
            -addext "subjectAltName=IP:${PUBLIC_IP},IP:127.0.0.1,DNS:localhost" >/dev/null 2>&1 || \
        openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
            -keyout "${TLS_KEY}" -out "${TLS_CERT}" \
            -subj "/CN=${PUBLIC_IP}" >/dev/null 2>&1 || true
        chmod 600 "${TLS_KEY}" 2>/dev/null || true
        chmod 644 "${TLS_CERT}" 2>/dev/null || true
    fi
fi
if [ -f "${SCRIPT_DIR}/https_proxy.py" ] && [ -f "${TLS_CERT}" ] && command -v python3 >/dev/null 2>&1; then
    install -m 755 "${SCRIPT_DIR}/https_proxy.py" /usr/local/bin/cloudphone_https_proxy.py
    cat >/etc/systemd/system/cloudphone-https.service <<'EOF'
[Unit]
Description=CloudPhone HTTPS Proxy (WebGPU Secure Context on :8080)
After=network-online.target cloudphone-agent.service
Wants=cloudphone-agent.service

[Service]
Type=simple
Environment=CLOUDPHONE_HTTPS_PORT=8080
Environment=CLOUDPHONE_BACKEND_PORT=8081
ExecStart=/usr/bin/python3 /usr/local/bin/cloudphone_https_proxy.py
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable --now cloudphone-https.service || true
    systemctl restart cloudphone-https.service || true
    echo "HTTPS WebGPU proxy enabled: https://${PUBLIC_IP}:8080/"
fi

echo "== [6/7] firewall (ufw, only if active) =="
if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q "Status: active"; then
    ufw allow 8080/tcp >/dev/null || true
    ufw allow 8443/tcp >/dev/null || true
    ufw allow 3478/tcp >/dev/null || true
    ufw allow 3478/udp >/dev/null || true
    ufw allow 49152:49200/udp >/dev/null || true
    echo "ufw rules added for 8080/tcp, 8443/tcp (HTTPS WebGPU), 3478/tcp+udp, 49152:49200/udp"
else
    echo "ufw not active; make sure the VPS provider forwards TCP 8080, TCP 8443 (HTTPS WebGPU), TCP/UDP 3478, UDP 49152-49200"
fi

echo "== [7/7] Android trims (adb) =="
redroid_listening=0
if command -v ss >/dev/null 2>&1; then
    ss -ltn 2>/dev/null | grep -q ':5555 ' && redroid_listening=1
else
    (exec 3<>/dev/tcp/127.0.0.1/5555) 2>/dev/null && redroid_listening=1
fi
if ! command -v adb >/dev/null 2>&1; then
    echo "adb not installed; skipping Android trims"
elif [ "$redroid_listening" != "1" ]; then
    echo "redroid adb port 5555 not listening yet; run 'cd deploy && docker compose up -d --build', then re-run this script"
else
    adb connect 127.0.0.1:5555 >/dev/null 2>&1 || true
    booted=""
    for _ in $(seq 1 45); do
        booted="$(adb -s 127.0.0.1:5555 shell getprop sys.boot_completed 2>/dev/null | tr -d '\r\n' || true)"
        [ "$booted" = "1" ] && break
        sleep 2
    done
    if [ "$booted" = "1" ]; then
        ADB="adb -s 127.0.0.1:5555 shell"
        $ADB settings put global window_animation_scale 0
        $ADB settings put global transition_animation_scale 0
        $ADB settings put global animator_duration_scale 0
        for pkg in \
            com.android.wallpaper.livepicker \
            com.android.printspooler \
            com.android.dreams.basic; do
            $ADB pm disable-user --user 0 "$pkg" >/dev/null 2>&1 || true
        done
        echo "Android animations disabled and background packages trimmed"
    else
        echo "redroid adb not ready yet (still booting?); re-run this script once sys.boot_completed=1"
    fi
fi

echo
echo "DONE. Useful checks:"
echo "  systemctl status cloudphone-agent --no-pager"
echo "  curl -s http://127.0.0.1:8080/healthz"
echo "  journalctl -u cloudphone-agent -f"
echo "  adb -s 127.0.0.1:5555 shell dumpsys SurfaceFlinger | grep -i redroid"
echo "Open https://${PUBLIC_IP}:8080/ for WebGPU (auto-falls back to WebGL2 if unsupported)."
