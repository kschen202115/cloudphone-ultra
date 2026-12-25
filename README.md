# cloudphone-ultra

2 核无 GPU ARM64 VPS（甲骨文） 上的 Redroid 12 云手机：自研 HWC2 模块（NEON 2D 合成 + 脏矩形 I420 转码 → 共享内存 + Unix Socket 唤醒）+ 单进程 C++ Agent（HTTP `/offer` 信令 + libx264 + libopus + libdatachannel WebRTC/DataChannel + `/dev/uinput` 触控 & `adb` 注入回退）+ Coturn + 纯原生 WebRTC 前端。

---

## 1. 目录结构

```text
cloudphone-ultra/
├── README.md
├── hwc_patch/
│   ├── hwc_fastpath.h              # NEON/scalar BT.601 I420 转换 + ShmFrameHeader + 共享内存 + notify socket
│   ├── hwcomposer_redroid.cpp      # 完整 HWC2 HAL 模块（替换 Redroid 自带 hwcomposer.redroid.so）
│   └── include/                    # 从 AOSP 复制的 HWC2/gralloc/graphics 头文件（NDK 即可编译，无需 AOSP 树）
├── agent/
│   ├── CMakeLists.txt
│   └── cloudphone_agent.cpp        # 单二进制 Agent（HTTP /offer、PeerConnection、x264、uinput、adb 注入回退）
├── audio_patch/
│   ├── audio_tap_protocol.h        # ATAP PCM 数据报协议头与默认 socket 路径
│   ├── audio_primary_redroid.cpp   # Android 12 ARM64 音频 HAL tap 实现
│   └── audio_shim_wrap.cpp         # 委托原厂 audio.primary.stock.so 的包装层（发送 ATAP PCM）
├── scripts/
│   ├── build_deps.sh               # 安装依赖并编译安装 libdatachannel v0.21.2
│   ├── build_agent.sh              # 编译 Agent → deploy/artifacts/cloudphone_agent
│   ├── build_hwc.sh                # 用 Android NDK 编译 HWC → deploy/artifacts/hwcomposer.redroid.so
│   ├── build_audio_hal.sh          # 用 Android NDK 交叉编译音频 HAL / 包装层产物
│   └── deploy_all.sh               # 一键部署（依赖检测/Agent 编译/拉取 Release HWC/宿主机优化/无 KVM 启动）
└── deploy/
    ├── Dockerfile                  # redroid/redroid:12.0.0-latest + 自定义 HWC + Agent + 前端
    ├── docker-compose.yml          # redroid1（无 KVM）+ coturn
    ├── turnserver.conf             # Coturn 配置（NAT external-ip、relay 端口、凭据）
    ├── optimize_host.sh            # 内核模块、ZRAM、预创建 shm、安装 Agent/systemd、udev、防火墙、Android 瘦身
    ├── cloudphone-agent.service    # 宿主机 systemd 单元
    ├── index.html                  # WebRTC 视频 + DataChannel 6 字节触控协议前端
    └── artifacts/
        └── hwcomposer.redroid.so   # 已用 NDK r25b 编译好的 HWC
```

---

## 2. 核心设计说明

- **无 KVM 部署**：`deploy/docker-compose.yml` 使用 `privileged: true` + `androidboot.redroid_gpu_mode=guest`，不挂载 `/dev/kvm`（针对甲骨文等无kvm的服务器）。
- **HWC2 软件合成路径**：`validateDisplay` 逐层检查是否能由 CPU 合成器精确绘制——支持 RGBA/RGBX 缓冲的 8 种翻转/旋转 transform、任意缩放（双线性）、基于缓冲尺寸缓存的子矩形 source crop、plane alpha、`NONE`/`PREMULTIPLIED`/`COVERAGE` 混合以及 `SOLID_COLOR` 纯色层；全部层可合成时统一走 `DEVICE`（纯色层保持 `SOLID_COLOR`），`presentDisplay` 只重绘 damage 包围盒（向外对齐到偶数像素），跳过被不透明层完全遮挡的区域，顶层不透明全屏层直接 NEON 转 I420，其余在内部 RGBA 缓冲中按 z 序软件合成后转 I420；仅当存在无法精确合成的层（未曾见过全帧尺寸的子矩形 source crop、非 RGBA/大小不匹配的 gralloc buffer、`SIDEBAND` 等）时整帧回退 `CLIENT`（SwiftShader），并将首个失败图层与原因限频写入 logcat 与 `dumpsys` 诊断（`fallback_reasons`/`last_fallback`）。`seq` 递增后通过 Unix datagram 唤醒 Agent。
- **触控与按键注入**：浏览器 pointer 事件 → 6 字节小端二进制 DataChannel（`u8 type(0=down,1=move,2=up,3=key), u8 slot, u16 x, u16 y`）→ Agent 写入 `/dev/uinput`（已彻底移除 ADB 触控模式，仅使用低延迟 `uinput` 注入，断连时自动释放所有按下的触控点）。
- **宿主机 systemd Agent**：默认运行在宿主机，通过 `./data/redroid1:/data` 与容器共享 `hwc_fb.shm` 和 `hwc_notify.sock`。

---

## 3. 编译与快速部署

### 3.1 编译产物（在 VPS 或同架构 Linux 上）

```bash
cd /opt/cloudphone-ultra

# 1) 编译 Agent（首次会自动安装依赖并编译 libdatachannel v0.21.2）
bash scripts/build_agent.sh
# 产物：deploy/artifacts/cloudphone_agent

# 2) （可选）重新编译 HWC（需联网下载 Android NDK r25b，仓库已自带预编译产物）
bash scripts/build_hwc.sh
# 产物：deploy/artifacts/hwcomposer.redroid.so
```

### 3.2 一键部署与启动

仓库已公开，可直接克隆并在 VPS 上运行一键脚本 `scripts/deploy_all.sh`（自动完成依赖检测、Agent 编译、从 GitHub Release 补齐 `hwcomposer.redroid.so`、宿主机优化、无 KVM 启动与二次瘦身）：

```bash
git clone [https://github.com/kschen202115/cloudphone-ultra.git](https://github.com/kschen202115/cloudphone-ultra.git) /opt/cloudphone-ultra
cd /opt/cloudphone-ultra
sudo bash scripts/deploy_all.sh
```

可通过环境变量自定义分辨率、帧率及可选的容器 CPU/内存上限（默认分辨率 `720×1280`、`DPI=240`、`25fps`；`redroid1` 与 `coturn` 默认**不限制** CPU 和内存）：

```bash
export REDROID_WIDTH=720 REDROID_HEIGHT=1280 REDROID_DPI=240 REDROID_FPS=25 CLOUDPHONE_BITRATE=1400
# 可选：按需限制容器资源（不设置则默认不限制）
# export REDROID_CPUS=1.5 REDROID_MEM_LIMIT=3g
# export COTURN_CPUS=0.5 COTURN_MEM_LIMIT=512m
sudo bash scripts/deploy_all.sh
```

> 注意：`deploy/optimize_host.sh` 会自动读取已有的 `deploy/.env` 与 `/etc/cloudphone/agent.env`，并将 `REDROID_WIDTH`/`REDROID_HEIGHT`/`REDROID_DPI`/`REDROID_FPS` 持久化写入 `deploy/.env`，确保后续直接执行 `cd deploy && docker compose up -d --build` 时容器分辨率始终与 Agent 一致。如需变更分辨率，传入新环境变量重新运行 `bash deploy/optimize_host.sh` 并重建 `redroid1` 即可。
>
> 一键部署收尾阶段默认（`INSTALL_MICROG_VIA=1`）还会通过 ADB 自动拉取并安装 **microG**（`GmsCore` + `Companion`）、**Via 浏览器**（默认 `https://res.viayoo.com/v1/via-release-cn.apk`，并设为默认浏览器）以及 **模拟定位工具**（`0xfnzero/gps-locator` / `com.gpsupdater.app`，授予位置权限并放行 `mock_location`）；可通过 `VIA_APK_URL`/`VIA_APK_PATH`、`GPS_LOCATOR_APK_URL`/`GPS_LOCATOR_APK_PATH`、`MICROG_CACHE_DIR` 覆盖，或设 `INSTALL_MICROG_VIA=0` 跳过。

```bash
# 1) 上传项目到 VPS（本地执行）
scp -r cloudphone-ultra root@<VPS_IP>:/opt/

# 2) 宿主机优化、预创建 0666 shm、安装 systemd 服务
ssh root@<VPS_IP>
cd /opt/cloudphone-ultra
bash deploy/optimize_host.sh

# 3) 构建 Redroid 镜像并启动 redroid1 + coturn（无 KVM）
cd deploy
docker compose up -d --build
cd ..

# 4) 等待 Android 启动完成后再次执行瘦身与关闭触摸调试显示
adb connect 127.0.0.1:5555
adb -s 127.0.0.1:5555 wait-for-device
bash deploy/optimize_host.sh
adb -s 127.0.0.1:5555 shell "settings put system pointer_location 0 && settings put system show_touches 0"
```

### 3.3 验证

```bash
systemctl status cloudphone-agent.service --no-pager
curl -s [http://127.0.0.1:8080/healthz](http://127.0.0.1:8080/healthz)
docker ps
adb -s 127.0.0.1:5555 shell getprop sys.boot_completed
```

浏览器打开 `http://<VPS_IP>:8080/`，确认显示 `已连接（视频 + 触控）`，测试画面点击/滑动及「返回 / 主页 / 多任务」按钮。

---

## 2.1 音频下行（Audio HAL Tap + Opus WebRTC）

- **包装层捕获**：`audio.primary.default.so` 委托原厂 `audio.primary.stock.so`（32/64 位），在 `wrapped_write` 中将 PCM 数据封装为 `ATAP` 数据报发送到 `/data/local/tmp/audio_pcm.sock`（宿主机映射为 `./data/redroid1/local/tmp/audio_pcm.sock`）。`deploy/optimize_host.sh` 会自动写入并保留 `CLOUDPHONE_AUDIO_SOCK` 及 `/etc/cloudphone/turnserver.conf` 中的 TURN 凭据与 IP，避免二次部署时丢失。
- **Opus 编码与健康检查**：`cloudphone_agent` 接收 `ATAP` PCM 并通过 `libopus` 编码发送到 WebRTC 音轨；`GET /healthz` 返回 `track_open` 与 `audio_frames_sent`。
- **前端音量控制**：`deploy/index.html` 提供 **音量- / 音量+**（按键 `114` / `115`）、**静音/取消静音** 与 **本地音量** 滑块（`0–100%`）。

---

## 4. 端口、NAT 与 TURN

| 端口 | 协议 | 用途 |
|---|---|---|
| 8080 | TCP | Agent HTTP（页面 + `POST /offer`） |
| 3478 | TCP + UDP | Coturn TURN/STUN |
| 49152-49200 | UDP | Coturn relay 端口段 |

修改 TURN 密码需同步配置并重启服务：

1. **TURN 凭据与配置**：首次运行 `deploy/optimize_host.sh` 或 `scripts/deploy_all.sh` 时会自动探测公网/私网 IP 并生成随机强密码写入 `/etc/cloudphone/turnserver.conf` 和 `/etc/cloudphone/agent.env`（也可提前通过 `CLOUDPHONE_TURN_USER` / `CLOUDPHONE_TURN_PASS` / `CLOUDPHONE_PUBLIC_IP` / `CLOUDPHONE_PRIVATE_IP` 环境变量指定；二次部署会自动保留已有配置）。
2. **修改方式**：
   - 编辑 `deploy/turnserver.conf` 中的 `user=webrtcuser:<新密码>`；
   - 编辑 `deploy/index.html` 中的 `CONFIG.TURN_PASS`（作为本地回退/默认提示）；
   - 重新执行 `bash deploy/optimize_host.sh`（会将 `CLOUDPHONE_TURN_PASS` 写入 `/etc/cloudphone/agent.env` 并更新 `/opt/cloudphone/index.html`）；
   - 重启 `cloudphone-agent.service` 与 `coturn`（`systemctl restart cloudphone-agent.service && (cd deploy && docker compose restart coturn)`）。
3. **网页鉴权说明**：打开网页后需在密码框输入 TURN 密码并通过 `POST /offer` 的 `X-Turn-Password` 校验（服务端读取 `CLOUDPHONE_TURN_PASS`）。

---

## 5. 性能与安全提示

- 日常检查：`ps -o pid,pcpu,rss,etime,cmd -C cloudphone_agent`、`docker stats --no-stream redroid1 coturn`。
- HWC 诊断：`adb -s 127.0.0.1:5555 shell dumpsys SurfaceFlinger | grep -A12 "Redroid Ultra HWC"` 可查看 `frames`（device/client/full/dirty）、`features`（solid/scaled/transformed/blended）、`last_fallback` 与 `fallback_reasons`；若 `client` 持续增长，按 `fallback_reasons` 定位无法由 CPU 合成器精确绘制的图层。
- `POST /offer` 已支持基于 `CLOUDPHONE_TURN_PASS`（`X-Turn-Password` 请求头）的密码校验（未匹配返回 `401`），但公网暴露 `8080` 仍建议结合防火墙白名单或前置反向代理/HTTPS。
- 产物与发布：`scripts/deploy_all.sh` 会自动编译 `cloudphone_agent` 并从 GitHub Release `latest`（当前为 `v0.2.0-artifacts`）补齐 `hwcomposer.redroid.so` 及 32/64 位音频 HAL 包装层/原厂库；重跑一键脚本会保留 `./deploy/data/redroid1` 安卓数据目录以及 `/etc/cloudphone/turnserver.conf` 现有配置。
