# cloudphone-ultra

2 核无 GPU ARM64 VPS 上的 Redroid 12 云手机：自研 HWC2 模块（NEON 2D 合成 + 脏矩形 I420 转码 → 共享内存 + Unix Socket 唤醒）+ 单进程 C++ Agent（HTTP `/offer` 信令 + libx264 + libdatachannel WebRTC/DataChannel + `/dev/uinput` 触控）+ Coturn + 纯原生 WebRTC 前端。

没有 scrcpy、没有 FFmpeg/RTSP/MediaMTX、没有 Python 轮询、没有 `adb shell input`。

---

## 1. 目录结构

```text
cloudphone-ultra/
├── README.md
├── colab/
│   └── colab_build_hwc.sh          # 在 Google Colab 编译 HWC 模块并回写 Google Drive
├── hwc_patch/
│   ├── hwc_fastpath.h              # NEON/scalar BT.601 I420 转换 + ShmFrameHeader + 共享内存 + notify socket
│   ├── hwcomposer_redroid.cpp      # 完整 HWC2 HAL 模块（替换 Redroid 自带 hwcomposer.redroid.so）
│   └── include/                    # 从 AOSP 复制的 HWC2/gralloc/graphics 头文件（NDK 即可编译，无需 AOSP 树）
├── agent/
│   ├── CMakeLists.txt
│   └── cloudphone_agent.cpp        # 单二进制 Agent（HTTP /offer、PeerConnection、x264、uinput）
├── scripts/
│   ├── build_deps.sh               # 安装依赖并编译安装 libdatachannel v0.21.2
│   ├── build_agent.sh              # 编译 Agent → deploy/artifacts/cloudphone_agent
│   └── build_hwc.sh                # 用 Android NDK 编译 HWC → deploy/artifacts/hwcomposer.redroid.so
└── deploy/
    ├── Dockerfile                  # redroid/redroid:12.0.0-latest + 自定义 HWC + Agent + 前端
    ├── docker-compose.yml          # redroid1 + coturn
    ├── turnserver.conf             # Coturn 配置（NAT external-ip、relay 端口、凭据）
    ├── optimize_host.sh            # 内核模块、ZRAM、预创建 shm、安装 Agent/systemd、udev、防火墙、Android 瘦身
    ├── cloudphone-agent.service    # 宿主机 systemd 单元
    ├── index.html                  # WebRTC 视频 + DataChannel 6 字节触控协议前端
    └── artifacts/
        └── hwcomposer.redroid.so   # 已用 NDK r25b 编译好的 HWC（与 Colab 脚本产物同源）
```

---

## 2. 对原指南的关键修正

| 指南说法 | 实际情况 / 本实现 |
|---|---|
| `m -j8 hwcomposer.drm`，在完整 AOSP 树里编 HWC | Redroid 12 实际加载 `/vendor/lib64/hw/hwcomposer.redroid.so`，它是**闭源预编译**的，不在 AOSP 源码树里。本实现改为自写独立 HWC2 HAL 模块（`hwc_patch/hwcomposer_redroid.cpp`），只需 Android NDK r25b 即可编译，**不需要 repo sync / Soong / 付费 High-RAM Colab**。 |
| `repo init ... redroid-12.0.0` | Colab 脚本不再同步 AOSP（省时且避免失败）；如仍要参考 manifest：`repo init -u https://github.com/remote-android/platform_manifests.git -b redroid-12.0.0 --depth=1 --git-lfs`。 |
| HWC 修改要点 | `validateDisplay()`：全部图层可 2D 合成时（RGBA/RGBX 4bpp、无旋转缩放、全 buffer crop、1:1、blend NONE/PREMULTIPLIED、alpha=1、合法 gralloc.redroid handle、size 匹配）全部标 `DEVICE`（会覆盖 SurfaceFlinger 的 CLIENT 提示）；否则全部回退 `CLIENT`，由 SurfaceFlinger 合成到 client target。`presentDisplay()`：顶层不透明全屏层直接 NEON 转 I420；否则软件合成到内部 RGBA 缓冲；只转换脏矩形包围盒；`seq` release 递增后发送 1 字节 Unix datagram 唤醒 Agent。 |
| `TouchPacket` 12 字节 | 统一为 **6 字节小端**：`u8 type(0=down,1=move,2=up,3=key), u8 slot, u16 x, u16 y`。 |
| 内置 HTTP 用 cpp-httplib | 改为 Agent 内约 250 行 POSIX socket HTTP/1.1 服务：`POST /offer`、`OPTIONS`、`GET /healthz`、`GET /`，不引入额外头文件依赖。 |
| Agent 放容器里 | 默认 Agent 跑在**宿主机 systemd**：`/dev/uinput` 在宿主机创建 `redroid-virtual-touch` 设备并 `chmod 0666 /dev/input/eventX`；容器通过 `./data/redroid1:/data` 与 `/dev/input:/dev/input` 共享 shm/socket 和输入设备。镜像里仍保留 `/vendor/bin/cloudphone_agent`。 |
| HWC 直接用 `/data/local/tmp` | 容器内 HWC 仍用 `/data/local/tmp/hwc_fb.shm`、`/data/local/tmp/hwc_notify.sock`；宿主机对应路径是 `deploy/data/redroid1/local/tmp/...`。由于 `/data/local/tmp` 是 `0771 shell:shell`，HWC(system uid) 无法创建文件，所以由 `optimize_host.sh`/Agent 以 root 预先创建 `0666` 的 shm 文件，HWC 只打开已有文件。 |

---

## 3. 你需要做的操作

### 3.1 Colab 编译 HWC（按你的要求，Colab 部分由你操作）

说明：Colab 只用来编 `hwcomposer.redroid.so`（x86_64 Linux 上跑 NDK 交叉编译，几秒完成）。Agent 是 ARM64 glibc 二进制，必须在 VPS 上编译（`scripts/build_agent.sh`）。仓库里已放了一份用相同 NDK r25b 编译好的 `deploy/artifacts/hwcomposer.redroid.so`，你想直接跳过 Colab 也可以；下面是从零用 Colab 复现的步骤：

1. 把整个 `cloudphone-ultra` 文件夹上传到 Google Drive，路径为 `MyDrive/cloudphone-ultra/`（保持 `colab/`、`hwc_patch/`、`scripts/` 的相对结构）。
2. 打开 <https://colab.research.google.com> → 新建笔记本 → 运行时类型选 **CPU**（免费版即可，不需要 GPU，也不需要 High-RAM）。
3. 第 1 个代码格执行：

   ```python
   from google.colab import drive
   drive.mount('/content/drive')
   ```

4. 第 2 个代码格执行：

   ```bash
   !bash /content/drive/MyDrive/cloudphone-ultra/colab/colab_build_hwc.sh
   ```

   脚本会：
   - 把 `hwc_patch/`、`scripts/` 复制到 `/content/cloudphone-ultra`（本地盘，避免 Drive FUSE 慢）；
   - 下载 Android NDK r25b（linux x86_64，约 700 MB）到 `/content/android-ndk-r25b`；
   - 调用 `scripts/build_hwc.sh` 编译，并用 `llvm-nm` 检查导出符号 `HMI`；
   - 把产物复制到 Drive：
     - `MyDrive/redroid_hwc_out/hwcomposer.redroid.so`
     - `MyDrive/cloudphone-ultra/deploy/artifacts/hwcomposer.redroid.so`

5. 在 Colab 文件面板里下载 `redroid_hwc_out/hwcomposer.redroid.so`，然后放到 VPS 项目的 `cloudphone-ultra/deploy/artifacts/hwcomposer.redroid.so`（或把 Drive 上更新后的整个 `cloudphone-ultra` 文件夹重新上传到 VPS）。

如果 Drive 里项目路径不同，可在执行前设置：

```bash
%env CLOUDPHONE_PROJECT_SRC=/content/drive/MyDrive/你的路径/cloudphone-ultra
```

### 3.2 上传项目到 VPS 并部署

下面假设项目在本地 `cloudphone-ultra/`，VPS 为 `root@82.70.224.161`：

```bash
# 1) 上传项目到 VPS（在本地电脑执行；如已上传可跳过）
scp -r cloudphone-ultra root@82.70.224.161:/opt/

# 2) 登录 VPS
ssh root@82.70.224.161
cd /opt/cloudphone-ultra

# 3) 编译 Agent（首次会装依赖 + 编译安装 libdatachannel v0.21.2，约几分钟）
bash scripts/build_agent.sh
# 产物：deploy/artifacts/cloudphone_agent

# 4) 确认 HWC 产物存在（Colab 下载的文件，或仓库自带预编译版）
ls -lh deploy/artifacts/hwcomposer.redroid.so
# 也可以直接在 VPS 上重编（会下载 NDK r25b 约 700MB）：
# bash scripts/build_hwc.sh

# 5) 宿主机准备 + 安装/启动 Agent（先预创建 0666 的共享内存文件）
bash deploy/optimize_host.sh

# 6) 构建镜像并启动 Redroid + Coturn
cd deploy
docker compose up -d --build
cd ..

# 7) 等 Redroid 启动（约 30~60 秒）后再执行一次：关闭动画、裁剪后台包、确认服务
sleep 40
bash deploy/optimize_host.sh
```

> 第 5 步必须在第 6 步之前（或至少保证 `deploy/data/redroid1/local/tmp/hwc_fb.shm` 在容器首次启动前存在且为 0666），否则容器内 HWC 没有权限在 `/data/local/tmp` 创建文件。

### 3.3 验证

```bash
# Agent 状态
systemctl status cloudphone-agent --no-pager
journalctl -u cloudphone-agent -n 80 --no-pager

# 健康检查（seq 应随画面变化增长；frames_encoded/frames_sent 在有人观看时增长）
curl -s http://127.0.0.1:8080/healthz

# 容器与 Android
docker ps
adb connect 127.0.0.1:5555
adb -s 127.0.0.1:5555 shell getprop sys.boot_completed
adb -s 127.0.0.1:5555 logcat -d -s RedroidUltraHWC | tail -20
adb -s 127.0.0.1:5555 shell dumpsys SurfaceFlinger | grep -i -A2 "Redroid Ultra HWC"

# 触控设备是否被 Android 识别
adb -s 127.0.0.1:5555 shell getevent -lp 2>/dev/null | grep -i -B2 -A12 "redroid-virtual-touch"
adb -s 127.0.0.1:5555 shell dumpsys input | grep -i -A6 "redroid-virtual-touch"
```

浏览器（Chrome / Edge）打开：

```text
http://82.70.224.161:8080/
```

- 页面状态应依次显示：创建 WebRTC 会话 → 发送 offer 并等待 answer → 已收到 answer，ICE 协商中 → 收到视频流 → 已连接（视频 + 触控）。
- 在视频画面上点击/滑动进行触控；下方按钮为「返回 / 主页 / 多任务」。
- 如果页面打不开：确认 VPS 公网已放行 TCP 8080。
- 如果页面打开但 ICE 失败：见下面「端口与 TURN」。

---

## 4. 端口、NAT 与 TURN

需要 VPS 公网可达的端口：

| 端口 | 协议 | 用途 |
|---|---|---|
| 8080 | TCP | Agent HTTP（页面 + `POST /offer`） |
| 3478 | TCP + UDP | Coturn TURN/STUN |
| 49152-49200 | UDP | Coturn relay 端口段 |

`deploy/turnserver.conf` 按 NAT 环境配置：

```ini
external-ip=82.70.224.161/10.0.0.240
relay-ip=10.0.0.240
min-port=49152
max-port=49200
user=webrtcuser:CpUltra_Turn_7f3K9xQ2
```

部署前在 VPS 上核对内网 IP：

```bash
ip -4 addr show scope global | grep inet
```

如果内网地址不是 `10.0.0.240`，把 `external-ip=82.70.224.161/<内网IP>` 和 `relay-ip=<内网IP>` 改掉，然后：

```bash
cd /opt/cloudphone-ultra/deploy
docker compose restart coturn
```

并确认 VPS 商家把公网 `82.70.224.161` 的上述端口映射/转发到这台实例（若 NAT 只转发部分端口，需要把 3478 和 49152-49200 加进转发规则，或把 `min-port/max-port` 改到已放行的端口段并同步改 `docker-compose.yml` 无需改、但防火墙要放行）。

**修改 TURN 密码**（三处必须一致）：

1. `deploy/turnserver.conf` 的 `user=webrtcuser:新密码`；
2. `deploy/index.html` 里的 `TURN_USER` / `TURN_PASS`；
3. 重新运行 `bash deploy/optimize_host.sh`（它会从 `turnserver.conf` 解析用户名密码写入 `/etc/cloudphone/agent.env`，并重新安装 `index.html` 到 `/opt/cloudphone/`），然后 `systemctl restart cloudphone-agent`、`cd deploy && docker compose restart coturn`。

Agent 默认通过 `127.0.0.1:3478` 访问本机 Coturn，TURN 对浏览器通告的是 `external-ip` 公网地址。若想让 Agent 不使用 TURN（仅本地调试），在 `/etc/cloudphone/agent.env` 设置 `CLOUDPHONE_TURN_HOST=none`、`CLOUDPHONE_STUN=none` 并重启服务。

---

## 5. 性能与验收

- **待机**：Agent 主循环阻塞在 `poll()`（HWC notify socket + 自唤醒 pipe，超时 1 秒），没有新帧时完全不编码；静态画面下 Agent CPU 应接近 0%，容器总 CPU 应 < 8%。
- **编码**：x264 `ultrafast` + `zerolatency`，baseline、单线程、无 B 帧、无 CABAC、无去块滤波、`b_intra_refresh=0`，每 2 秒一个真实 IDR；新观看者/PLI 通过 `pic_in_.i_type = X264_TYPE_IDR` 立即强制 IDR。帧率上限 25fps，HWC 通知在编码期间到达时合并到最新帧。
- **HWC**：顶层不透明全屏层零拷贝 NEON 转码；多图层走内部 RGBA 缓冲软件合成；只转换脏矩形包围盒；不可快速合成的帧（旋转/缩放/特殊格式/纯色层等）整体回退 CLIENT，由 SurfaceFlinger 写入 client target 后直接转换。
- **触控**：浏览器 pointer 事件 → 6 字节二进制 DataChannel（可靠有序）→ Agent → `/dev/uinput` 多点触控 Protocol B；按钮发送 Linux keycode（KEY_BACK=158、KEY_HOMEPAGE=172、KEY_APPSELECT=580）。

检查命令：

```bash
ps -o pid,pcpu,rss,etime,cmd -C cloudphone_agent
docker stats --no-stream redroid1 coturn
ps aux | grep -Ei 'scrcpy|ffmpeg|mediamtx' | grep -v grep || echo "no forbidden processes"
```

确认没有禁用组件：

```bash
ps aux | grep -Ei 'scrcpy|ffmpeg|mediamtx' | grep -v grep || echo OK
```

---

## 6. 故障排查

### HWC 没生效 / `healthz` 的 `seq` 一直是 0

```bash
adb -s 127.0.0.1:5555 logcat -d | grep -i -E 'RedroidUltraHWC|HwcHal|hwcomposer' | tail -30
adb -s 127.0.0.1:5555 shell ls -l /vendor/lib64/hw/hwcomposer.redroid.so
adb -s 127.0.0.1:5555 shell dumpsys SurfaceFlinger | grep -i "Redroid Ultra HWC"
```

- 日志出现 `HwcFastPath ready: 720x1280, shm=/data/local/tmp/hwc_fb.shm` 说明模块已加载并打开共享内存。
- 出现 `failed to initialise HwcFastPath`：检查宿主机 `deploy/data/redroid1/local/tmp/hwc_fb.shm` 是否存在且 `0666`；然后 `docker restart redroid1`。
- 日志完全没有 `RedroidUltraHWC`：镜像里还是旧 HWC，重新 `cd deploy && docker compose build --no-cache redroid1 && docker compose up -d`。

### 页面有画面但触控没反应

1. 宿主机 `journalctl -u cloudphone-agent | grep -E "uinput|chmod"`，应看到 `uinput touch device created: redroid-virtual-touch` 和 `chmod 0666 /dev/input/eventX`。
2. `ls -l /dev/input/event*` 宿主机存在该设备；`docker exec redroid1 ls -l /dev/input/` 容器里也能看到。
3. `adb -s 127.0.0.1:5555 shell getevent -lp | grep -i -A12 redroid-virtual-touch` 能看到设备。
4. 若 InputReader 没有热插拔识别（`dumpsys input` 里找不到设备），执行 `docker restart redroid1`（Agent 在宿主机保持运行，重启后 InputReader 启动时会扫描到 `/dev/input/eventX`）。
5. 仍不行时看 Agent 日志（把 `CLOUDPHONE_LOG_LEVEL=2` 写入 `/etc/cloudphone/agent.env` 后 `systemctl restart cloudphone-agent`），点屏幕应出现 `touch packet: type=0 ...`，说明 DataChannel 链路正常，问题只在 uinput → Android 这一段。

### 浏览器连不上 / 一直 ICE 协商中

```bash
ss -lntup | grep -E '8080|3478|4915|4920'
docker logs --tail 50 coturn
curl -s http://127.0.0.1:8080/healthz
```

- 确认 VPS 公网/防火墙放行 8080/tcp、3478/tcp+udp、49152-49200/udp。
- 确认 `turnserver.conf` 的 `external-ip` / `relay-ip` 与本机内网 IP 匹配。
- 在浏览器打开 `chrome://webrtc-internals` 查看 candidate 里是否有 `typ relay`（TURN 成功）；没有 relay 说明 Coturn/NAT 端口有问题。
- 临时排查可在 `index.html` 中只保留 TURN（或只保留 STUN）再试。

### Agent 启动失败

```bash
journalctl -u cloudphone-agent -n 50 --no-pager
ss -ltnp | grep 8080          # 端口被占用？
```

---

## 7. 本地验证结果与当前限制（如实说明）

截至本次交付，**VPS `82.70.224.161` 从开发环境无法建立 SSH 连接**（TCP 22 端口可连接，但 SSH banner 阶段被对端关闭；2222/80/443/8080/5555/3478 探测均被中间层接受但无响应），因此**没有在 VPS 上实际完成部署和联调**。以下是在本地（Apple Silicon macOS）完成的验证：

1. **HWC 快速路径**：NEON 与 scalar BT.601 转换在 720×1280 随机 RGBA 的全帧、子矩形、共享内存写入三种用例上逐字节一致（`bad=0`）。
2. **HWC2 HAL 模块主机测试**（同一份 `hwcomposer_redroid.cpp` + `hwc_fastpath.h`，链接 liblog 桩）：
   - `open`、能力查询、hotplug 回调（display 1 connected）、分辨率/刷新率/DPI 查询；
   - 单层不透明全屏 → DEVICE 快速路径，shm `seq`/damage/像素与期望一致，notify socket 收到唤醒字节，release fence 为空；
   - 双层（不透明底 + 半透明 PREMULTIPLIED 顶）→ DEVICE 软件合成 + NEON 混合，混合结果与期望一致；
   - 旋转图层 → 回退 CLIENT，changed composition types 正确，接受变更后由 client target 转换；
   - 回到 DEVICE；`dump` 输出统计正确。
3. **Agent**：使用 libdatachannel v0.21.2 + x264 在本地编译链接成功；用无头 libdatachannel 对端模拟浏览器完成端到端测试：
   - `POST /offer` 返回 answer（ICE gathering 立即 Complete；answer 含 `a=sendonly`、H.264 `packetization-mode=1`、SSRC/msid、datachannel `sendrecv`、host candidate）；
   - DTLS/SRTP 连接成功，DataChannel `touch` 打开，6 字节 down/move/up 包被 Agent 接收并解析（日志确认 `touch packet: type=0 slot=0 x=10 y=20` 等）；
   - 持续收到 H.264 RTP 包（测试中 6~10 秒收到 270~760 个 RTP 包、270~755 KB），检测到关键帧 NAL；PLI 触发后重新编码 IDR；
   - 连续第二个浏览器会话成功替换第一个会话；
   - `/healthz`、`/`（index.html 11874 字节）、OPTIONS CORS、400/404 错误路径均正常。
   - 本机没有 `/dev/uinput`，因此 **uinput 写入与 Android InputReader 识别未在本地验证**。
4. **HWC 交叉编译**：`scripts/build_hwc.sh` 用 NDK r25b 成功产出 `deploy/artifacts/hwcomposer.redroid.so`（81 KB），导出 `HMI`，NEEDED 仅 `liblog/libc++_shared/libm/libdl/libc`。

**还需要在 VPS 上确认的三件事**：

- Redroid 12 的 SurfaceFlinger / HWC2 service 实际加载本 HWC 并持续出帧（`dumpsys SurfaceFlinger`、`logcat -s RedroidUltraHWC`、`healthz.seq`）。
- 宿主机 `redroid-virtual-touch` uinput 设备在容器 `/dev/input` 中可见并被 Android InputReader 识别（必要时 `docker restart redroid1`）。
- 真实浏览器经公网 IP + Coturn（NAT）连通性，以及待机/活跃 CPU 是否达到目标。

另外提醒：当前 `POST /offer` 与页面**没有鉴权**，公网暴露 8080 等于任何人都能看到/操作这台云手机。建议用云防火墙限制来源 IP，或前置一层 Basic Auth 反向代理（同时把 `index.html` 的 `SIGNAL_BASE` 改成同源路径即可）。
