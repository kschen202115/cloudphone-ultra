// cloudphone_agent.cpp
// -----------------------------------------------------------------------------
// cloudphone-ultra: single-binary native agent for Redroid 12 (ARM64, GPU-less).
//
// One process, four jobs, all event-driven:
//   1. Shared-memory consumer of the custom HWC's I420 frame buffer
//      (/data/local/tmp/hwc_fb.shm) woken by a 1-byte Unix datagram
//      (/data/local/tmp/hwc_notify.sock).  A static screen = 0 wakeups = 0 % CPU.
//   2. ARM64 NEON libx264 encoder (ultrafast / zerolatency / baseline / 1 thread),
//      encodes only when the HWC published a new frame (VFR, capped at 25 fps).
//   3. libdatachannel WebRTC answerer: built-in HTTP server exposes POST /offer
//      (SDP offer -> SDP answer, ICE gathering completed before replying),
//      sends H.264 RTP (packetizer + RTCP SR + NACK responder + PLI handler).
//   4. DataChannel "touch" -> 6-byte binary TouchPacket -> /dev/uinput
//      (multi-touch Protocol B + Android key events).  No ADB, no scrcpy, no
//      JSON, no polling.
//
// Build: see CMakeLists.txt and ../scripts/build_agent.sh
// -----------------------------------------------------------------------------

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <sys/types.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <x264.h>
#include <rtc/rtc.hpp>
#ifdef HAVE_OPUS
#include <opus/opus.h>
#endif
#include "audio_tap_protocol.h"
#include "client_render_protocol.h"
#include "gles_relay.h"
#include "ws_server.h"

// Small portability shims so the agent can also be compiled on macOS for local
// signaling tests.  The production target is Linux (Debian ARM64).
#ifdef __APPLE__
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0
#endif
static inline int accept4(int fd, sockaddr* addr, socklen_t* len, int flags) {
    int cfd = accept(fd, addr, len);
    if (cfd >= 0 && (flags & SOCK_CLOEXEC)) fcntl(cfd, F_SETFD, FD_CLOEXEC);
    return cfd;
}
static inline int pipe2(int fds[2], int flags) {
    if (pipe(fds) != 0) return -1;
    if (flags & O_CLOEXEC) {
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    }
    if (flags & O_NONBLOCK) {
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
        fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
    }
    return 0;
}
#endif

// ---------------------------------------------------------------------------
// Shared memory layout -- MUST match hwc_patch/hwc_fastpath.h byte for byte.
// ---------------------------------------------------------------------------
namespace hwcfast {
struct alignas(64) ShmFrameHeader {
    std::atomic<uint64_t> seq;
    uint32_t width;
    uint32_t height;
    uint32_t yuv_size;
    uint32_t damage_x;
    uint32_t damage_y;
    uint32_t damage_w;
    uint32_t damage_h;
    uint32_t pad0;
    std::atomic<uint64_t> write_seq;
};
static_assert(sizeof(ShmFrameHeader) == 64, "ShmFrameHeader layout mismatch");
}  // namespace hwcfast

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static std::mutex g_log_mutex;
static int g_log_level = 1;  // 0 = quiet, 1 = info, 2 = debug

static void LogMsg(const char* level, const char* fmt, ...) {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    time_t t = std::chrono::system_clock::to_time_t(now);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char ts[32];
    snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
             static_cast<int>(ms));
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    fprintf(stderr, "%s [%s] %s\n", ts, level, msg);
    fflush(stderr);
}
#define LOGI(...) LogMsg("INFO", __VA_ARGS__)
#define LOGW(...) LogMsg("WARN", __VA_ARGS__)
#define LOGE(...) LogMsg("ERROR", __VA_ARGS__)
#define LOGD(...) do { if (g_log_level >= 2) LogMsg("DEBUG", __VA_ARGS__); } while (0)

// ---------------------------------------------------------------------------
// Configuration (environment variables)
// ---------------------------------------------------------------------------
struct Config {
    std::string shm_path = "/data/local/tmp/hwc_fb.shm";
    std::string sock_path = "/data/local/tmp/hwc_notify.sock";
    std::string layer_shm_path = "/data/local/tmp/hwc_layers.shm";
    std::string gles_sock_path = gles::kDefaultGlesSockPath;
    std::string listen_addr = "0.0.0.0";
    int http_port = 8080;
    std::string index_path = "/opt/cloudphone/index.html";

    // ICE: STUN + TURN.  The agent talks to Coturn on loopback (reliable from
    // inside a host-network container / host service); Coturn advertises the
    // public IP via external-ip=.
    std::string stun_url = "stun:stun.l.google.com:19302";
    std::string turn_host = "127.0.0.1";
    int turn_port = 3478;
    std::string turn_user = "webrtcuser";
    std::string turn_pass = "";

    int width = 720;
    int height = 1280;
    int fps = 25;
    int bitrate_kbps = 1400;
};

static std::string EnvStr(const char* name, const std::string& def) {
    const char* v = getenv(name);
    return (v && *v) ? std::string(v) : def;
}

static int EnvInt(const char* name, int def) {
    const char* v = getenv(name);
    if (!v || !*v) return def;
    int x = atoi(v);
    return x > 0 ? x : def;
}

static Config LoadConfig() {
    Config c;
    c.shm_path = EnvStr("CLOUDPHONE_SHM", c.shm_path);
    c.sock_path = EnvStr("CLOUDPHONE_SOCK", c.sock_path);
    c.layer_shm_path = EnvStr("CLOUDPHONE_LAYER_SHM", c.layer_shm_path);
    c.gles_sock_path = EnvStr("CLOUDPHONE_GLES_SOCK", c.gles_sock_path);
    c.listen_addr = EnvStr("CLOUDPHONE_LISTEN", c.listen_addr);
    c.http_port = EnvInt("CLOUDPHONE_PORT", c.http_port);
    c.index_path = EnvStr("CLOUDPHONE_INDEX", c.index_path);
    c.stun_url = EnvStr("CLOUDPHONE_STUN", c.stun_url);
    c.turn_host = EnvStr("CLOUDPHONE_TURN_HOST", c.turn_host);
    c.turn_port = EnvInt("CLOUDPHONE_TURN_PORT", c.turn_port);
    c.turn_user = EnvStr("CLOUDPHONE_TURN_USER", c.turn_user);
    c.turn_pass = EnvStr("CLOUDPHONE_TURN_PASS", c.turn_pass);
    c.width = EnvInt("CLOUDPHONE_WIDTH", c.width) & ~1;
    c.height = EnvInt("CLOUDPHONE_HEIGHT", c.height) & ~1;
    c.fps = std::min(60, std::max(5, EnvInt("CLOUDPHONE_FPS", c.fps)));
    c.bitrate_kbps = std::min(8000, std::max(300, EnvInt("CLOUDPHONE_BITRATE", c.bitrate_kbps)));
    g_log_level = EnvInt("CLOUDPHONE_LOG_LEVEL", 1);
    return c;
}

// ---------------------------------------------------------------------------
// Binary touch protocol (6 bytes, little-endian) -- matches deploy/index.html
//   type: 0 = down, 1 = move, 2 = up, 3 = key
//   slot: 0..9
//   x,y : screen coordinates (0..width, 0..height) or keycode in x when type==3
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct TouchPacket {
    uint8_t type;
    uint8_t slot;
    uint16_t x;
    uint16_t y;
};
#pragma pack(pop)
static_assert(sizeof(TouchPacket) == 6, "TouchPacket must be 6 bytes");

// ---------------------------------------------------------------------------
// /dev/uinput multi-touch + key injector (Protocol Type B)
// ---------------------------------------------------------------------------
#ifndef KEY_APPSELECT
#define KEY_APPSELECT 580
#endif
#ifndef KEY_HOMEPAGE
#define KEY_HOMEPAGE 172
#endif
#ifndef KEY_BACK
#define KEY_BACK 158
#endif

class UinputTouch {
public:
    ~UinputTouch() { Close(); }

    bool Init(int max_x, int max_y) {
        Close();
        max_x_ = std::max(1, max_x);
        max_y_ = std::max(1, max_y);
        fd_ = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) {
            LOGE("open /dev/uinput failed: %s", strerror(errno));
            return false;
        }
        auto set = [this](unsigned long req, int val) {
            if (ioctl(fd_, req, val) < 0) LOGD("uinput ioctl 0x%lx(%d) failed: %s", req, val, strerror(errno));
        };
        set(UI_SET_EVBIT, EV_KEY);
        set(UI_SET_EVBIT, EV_ABS);
        set(UI_SET_KEYBIT, BTN_TOUCH);
        set(UI_SET_KEYBIT, KEY_BACK);
        set(UI_SET_KEYBIT, KEY_HOMEPAGE);
        set(UI_SET_KEYBIT, KEY_APPSELECT);
        set(UI_SET_KEYBIT, KEY_POWER);
        set(UI_SET_KEYBIT, KEY_VOLUMEUP);
        set(UI_SET_KEYBIT, KEY_VOLUMEDOWN);
        set(UI_SET_ABSBIT, ABS_MT_SLOT);
        set(UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
        set(UI_SET_ABSBIT, ABS_MT_POSITION_X);
        set(UI_SET_ABSBIT, ABS_MT_POSITION_Y);
        set(UI_SET_ABSBIT, ABS_X);
        set(UI_SET_ABSBIT, ABS_Y);
        set(UI_SET_PROPBIT, INPUT_PROP_DIRECT);

        uinput_user_dev uidev{};
        snprintf(uidev.name, UINPUT_MAX_NAME_SIZE, "%s", kDeviceName);
        uidev.id.bustype = BUS_VIRTUAL;
        uidev.id.vendor = 0x1;
        uidev.id.product = 0x1;
        uidev.id.version = 1;
        uidev.absmin[ABS_MT_SLOT] = 0;
        uidev.absmax[ABS_MT_SLOT] = kMaxSlots - 1;
        uidev.absmin[ABS_MT_TRACKING_ID] = 0;
        uidev.absmax[ABS_MT_TRACKING_ID] = 65535;
        uidev.absmin[ABS_MT_POSITION_X] = 0;
        uidev.absmax[ABS_MT_POSITION_X] = max_x_ - 1;
        uidev.absmin[ABS_MT_POSITION_Y] = 0;
        uidev.absmax[ABS_MT_POSITION_Y] = max_y_ - 1;
        uidev.absmin[ABS_X] = 0;
        uidev.absmax[ABS_X] = max_x_ - 1;
        uidev.absmin[ABS_Y] = 0;
        uidev.absmax[ABS_Y] = max_y_ - 1;

        if (write(fd_, &uidev, sizeof(uidev)) != static_cast<ssize_t>(sizeof(uidev))) {
            LOGE("uinput write device descriptor failed: %s", strerror(errno));
            Close();
            return false;
        }
        if (ioctl(fd_, UI_DEV_CREATE) < 0) {
            LOGE("UI_DEV_CREATE failed: %s", strerror(errno));
            Close();
            return false;
        }
        LOGI("uinput touch device created: %s (%dx%d)", kDeviceName, max_x_, max_y_);
        FixupDeviceNodePermissions();
        return true;
    }

    bool valid() const { return fd_ >= 0; }

    // Called periodically by housekeeping: if Redroid restarts and clears
    // /dev/input, recreate our event node atomically with 0666 + gid 1004 so
    // Android's EventHub picks it up via IN_CREATE without a permission race.
    void EnsureNodeAlive() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (fd_ < 0) return;
        EnsureDeviceNodeLocked(false);
    }

    void Inject(const TouchPacket& p) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (fd_ < 0) return;
        if (p.type == 3) {
            uint16_t code = p.x;
            Emit(EV_KEY, code, 1);
            Emit(EV_SYN, SYN_REPORT, 0);
            Emit(EV_KEY, code, 0);
            Emit(EV_SYN, SYN_REPORT, 0);
            return;
        }
        if (p.slot >= kMaxSlots) return;
        const int slot = p.slot;
        const int x = std::min<int>(max_x_ - 1, std::max(0, static_cast<int>(p.x)));
        const int y = std::min<int>(max_y_ - 1, std::max(0, static_cast<int>(p.y)));
        if (p.type == 0) {  // down
            if (!slot_active_[slot]) {
                slot_active_[slot] = true;
                ++active_count_;
                ++tracking_id_;
                if (tracking_id_ > 65535) tracking_id_ = 1;
                Emit(EV_ABS, ABS_MT_SLOT, slot);
                Emit(EV_ABS, ABS_MT_TRACKING_ID, tracking_id_);
            } else {
                Emit(EV_ABS, ABS_MT_SLOT, slot);
            }
            Emit(EV_ABS, ABS_MT_POSITION_X, x);
            Emit(EV_ABS, ABS_MT_POSITION_Y, y);
            if (active_count_ == 1) Emit(EV_KEY, BTN_TOUCH, 1);
            Emit(EV_SYN, SYN_REPORT, 0);
        } else if (p.type == 1) {  // move
            if (!slot_active_[slot]) return;  // ignore stray move
            Emit(EV_ABS, ABS_MT_SLOT, slot);
            Emit(EV_ABS, ABS_MT_POSITION_X, x);
            Emit(EV_ABS, ABS_MT_POSITION_Y, y);
            Emit(EV_SYN, SYN_REPORT, 0);
        } else if (p.type == 2) {  // up
            if (!slot_active_[slot]) return;
            slot_active_[slot] = false;
            if (active_count_ > 0) --active_count_;
            Emit(EV_ABS, ABS_MT_SLOT, slot);
            Emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            if (active_count_ == 0) Emit(EV_KEY, BTN_TOUCH, 0);
            Emit(EV_SYN, SYN_REPORT, 0);
        }
    }

    // Release all active touch slots (e.g. when the browser disconnects mid-touch).
    void ReleaseAll() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (fd_ < 0 || active_count_ == 0) return;
        for (int slot = 0; slot < kMaxSlots; ++slot) {
            if (!slot_active_[slot]) continue;
            slot_active_[slot] = false;
            Emit(EV_ABS, ABS_MT_SLOT, slot);
            Emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        }
        active_count_ = 0;
        Emit(EV_KEY, BTN_TOUCH, 0);
        Emit(EV_SYN, SYN_REPORT, 0);
    }

private:
    static constexpr int kMaxSlots = 10;
    static constexpr const char* kDeviceName = "redroid-virtual-touch";

    void Emit(uint16_t type, uint16_t code, int32_t value) {
        input_event ev{};
        ev.type = type;
        ev.code = code;
        ev.value = value;
        ssize_t n = write(fd_, &ev, sizeof(ev));
        (void)n;
    }

    // Android's InputReader (system uid) must be able to open the event node.
    // Kernel/udev initially creates /dev/input/eventN as 0660 root:input, and
    // EventHub's inotify IN_CREATE races ahead of chmod() and permanently fails
    // with EACCES.  Atomically recreating the node via unlink+mknod(0666) with
    // umask(0) emits a fresh IN_CREATE that is immediately readable by Android.
    bool EnsureDeviceNodeLocked(bool force_recreate) {
#ifdef __linux__
        if (dev_path_.empty() || dev_rdev_ == 0) {
            for (int i = 0; i < 64; ++i) {
                char name_path[128];
                snprintf(name_path, sizeof(name_path), "/sys/class/input/event%d/device/name", i);
                int nfd = open(name_path, O_RDONLY | O_CLOEXEC);
                if (nfd < 0) continue;
                char buf[128] = {0};
                ssize_t n = read(nfd, buf, sizeof(buf) - 1);
                close(nfd);
                if (n <= 0) continue;
                while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
                if (strcmp(buf, kDeviceName) == 0) {
                    char dev_num_path[128];
                    snprintf(dev_num_path, sizeof(dev_num_path), "/sys/class/input/event%d/dev", i);
                    int dfd = open(dev_num_path, O_RDONLY | O_CLOEXEC);
                    if (dfd < 0) continue;
                    char dbuf[64] = {0};
                    ssize_t dn = read(dfd, dbuf, sizeof(dbuf) - 1);
                    close(dfd);
                    unsigned int maj = 0, min = 0;
                    if (dn > 0 && sscanf(dbuf, "%u:%u", &maj, &min) == 2) {
                        char pbuf[64];
                        snprintf(pbuf, sizeof(pbuf), "/dev/input/event%d", i);
                        dev_path_ = pbuf;
                        dev_rdev_ = makedev(maj, min);
                        break;
                    }
                }
            }
        }
        if (dev_path_.empty() || dev_rdev_ == 0) return false;

        struct stat st {};
        bool need = force_recreate;
        if (!need) {
            if (stat(dev_path_.c_str(), &st) != 0 || !S_ISCHR(st.st_mode) ||
                st.st_rdev != dev_rdev_ || (st.st_mode & 0777) != 0666 || st.st_gid != 1004) {
                need = true;
            }
        }
        if (!need) return true;

        // Ensure /dev/input exists in case the container recreated it.
        mkdir("/dev/input", 0755);
        mode_t old_umask = umask(0);
        unlink(dev_path_.c_str());
        int rc = mknod(dev_path_.c_str(), S_IFCHR | 0666, dev_rdev_);
        umask(old_umask);
        if (rc == 0) {
            if (chown(dev_path_.c_str(), 0, 1004) != 0) {
                LOGD("chown %s gid=1004 failed: %s", dev_path_.c_str(), strerror(errno));
            }
            LOGI("recreated %s (mode 0666, gid 1004) for EventHub", dev_path_.c_str());
            return true;
        }
        LOGW("mknod %s failed: %s", dev_path_.c_str(), strerror(errno));
        return false;
#else
        (void)force_recreate;
        return true;
#endif
    }

    void FixupDeviceNodePermissions() {
        for (int attempt = 0; attempt < 30; ++attempt) {
            if (EnsureDeviceNodeLocked(true)) return;
            usleep(100 * 1000);
        }
        LOGW("could not find /dev/input/event* for %s (check /dev/input bind mount)", kDeviceName);
    }

    void Close() {
        if (fd_ >= 0) {
            ioctl(fd_, UI_DEV_DESTROY);
            close(fd_);
            fd_ = -1;
        }
        dev_path_.clear();
        dev_rdev_ = 0;
    }

private:
    int fd_ = -1;
    int max_x_ = 720, max_y_ = 1280;
    std::mutex mutex_;
    bool slot_active_[kMaxSlots] = {false};
    int active_count_ = 0;
    int tracking_id_ = 0;
    std::string dev_path_;
    dev_t dev_rdev_ = 0;
};

// ---------------------------------------------------------------------------
// libx264 encoder (ARM64 NEON, 1 thread, baseline, zerolatency)
// ---------------------------------------------------------------------------
class FastX264Encoder {
public:
    ~FastX264Encoder() { Close(); }

    bool Init(int w, int h, int fps, int bitrate_kbps) {
        Close();
        width_ = w;
        height_ = h;
        fps_ = fps;
        pts_ = 0;
        x264_param_t param;
        x264_param_default_preset(&param, "ultrafast", "zerolatency");
        param.i_width = w;
        param.i_height = h;
        param.i_csp = X264_CSP_I420;
        param.i_fps_num = fps;
        param.i_fps_den = 1;
        param.i_timebase_num = 1;
        param.i_timebase_den = fps;
        param.b_vfr_input = 0;

        param.i_threads = 1;
        param.b_sliced_threads = 0;
        param.b_cabac = 0;
        param.b_deblocking_filter = 0;
        param.i_bframe = 0;
        param.i_scenecut_threshold = 0;
        // Periodic real IDRs (NOT intra-refresh) so a newly connected browser
        // and RTCP PLI/FIR requests can always be satisfied.
        param.b_intra_refresh = 0;
        param.i_keyint_max = fps * 2;
        param.i_keyint_min = fps;
        param.b_repeat_headers = 1;
        param.b_annexb = 1;
        param.i_nal_hrd = X264_NAL_HRD_NONE;

        param.rc.i_rc_method = X264_RC_ABR;
        param.rc.i_bitrate = bitrate_kbps;
        param.rc.i_vbv_max_bitrate = bitrate_kbps * 12 / 10;
        param.rc.i_vbv_buffer_size = bitrate_kbps / 2;

        if (x264_param_apply_profile(&param, "baseline") < 0) {
            LOGE("x264_param_apply_profile(baseline) failed");
            return false;
        }
        enc_ = x264_encoder_open(&param);
        if (!enc_) {
            LOGE("x264_encoder_open failed");
            return false;
        }
        x264_picture_init(&pic_in_);
        pic_in_.img.i_csp = X264_CSP_I420;
        pic_in_.img.i_plane = 3;
        pic_in_.img.i_stride[0] = w;
        pic_in_.img.i_stride[1] = w / 2;
        pic_in_.img.i_stride[2] = w / 2;
        LOGI("x264 ready: %dx%d @ %d fps, %d kbps, threads=1, baseline", w, h, fps, bitrate_kbps);
        return true;
    }

    bool valid() const { return enc_ != nullptr; }
    int width() const { return width_; }
    int height() const { return height_; }

    // `yuv_base` points at the Y plane in shared memory (zero copy).
    bool EncodeFromShm(uint8_t* yuv_base, bool force_idr, std::vector<uint8_t>& out_annexb) {
        if (!enc_ || !yuv_base) return false;
        pic_in_.img.plane[0] = yuv_base;
        pic_in_.img.plane[1] = yuv_base + static_cast<size_t>(width_) * height_;
        pic_in_.img.plane[2] = pic_in_.img.plane[1] + (static_cast<size_t>(width_) * height_) / 4;
        pic_in_.i_pts = pts_++;
        pic_in_.i_type = force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;

        x264_nal_t* nals = nullptr;
        int i_nals = 0;
        x264_picture_t pic_out;
        x264_picture_init(&pic_out);
        int frame_size = x264_encoder_encode(enc_, &nals, &i_nals, &pic_in_, &pic_out);
        if (frame_size <= 0) return false;
        out_annexb.resize(static_cast<size_t>(frame_size));
        size_t offset = 0;
        for (int i = 0; i < i_nals; ++i) {
            if (offset + nals[i].i_payload > out_annexb.size()) break;
            memcpy(out_annexb.data() + offset, nals[i].p_payload, static_cast<size_t>(nals[i].i_payload));
            offset += static_cast<size_t>(nals[i].i_payload);
        }
        out_annexb.resize(offset);
        return offset > 0;
    }

private:
    void Close() {
        if (enc_) {
            x264_encoder_close(enc_);
            enc_ = nullptr;
        }
    }
    x264_t* enc_ = nullptr;
    x264_picture_t pic_in_{};
    int width_ = 0, height_ = 0, fps_ = 25;
    int64_t pts_ = 0;
};

// ---------------------------------------------------------------------------
// Minimal HTTP/1.1 server (POSIX sockets, one request per connection)
// ---------------------------------------------------------------------------
struct HttpHandlers {
    std::function<std::string(const std::string& offer_sdp, const std::string& turn_pass, std::string& error)> on_offer;
    std::function<std::string()> on_status_json;
    std::function<std::string()> on_index_html;
    std::function<bool(int fd, const std::string& ws_key, const std::string& query)> on_ws_graphics;
};

class HttpServer {
public:
    ~HttpServer() { Stop(); }

    bool Start(const std::string& addr, int port, HttpHandlers handlers) {
        handlers_ = std::move(handlers);
        listen_fd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) {
            LOGE("http socket() failed: %s", strerror(errno));
            return false;
        }
        int one = 1;
        setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(static_cast<uint16_t>(port));
        if (addr.empty() || addr == "0.0.0.0") {
            sa.sin_addr.s_addr = htonl(INADDR_ANY);
        } else if (inet_pton(AF_INET, addr.c_str(), &sa.sin_addr) != 1) {
            LOGE("invalid listen address %s", addr.c_str());
            close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) < 0) {
            LOGE("http bind %s:%d failed: %s", addr.c_str(), port, strerror(errno));
            close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        if (listen(listen_fd_, 16) < 0) {
            LOGE("http listen failed: %s", strerror(errno));
            close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        stop_.store(false);
        thread_ = std::thread([this]() { Loop(); });
        LOGI("HTTP signaling listening on %s:%d", addr.c_str(), port);
        return true;
    }

    void Stop() {
        stop_.store(true);
        stop_.store(true);
        if (listen_fd_ >= 0) {
            shutdown(listen_fd_, SHUT_RDWR);
        }
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
        // Wait briefly for in-flight detached client handlers to drain.
        for (int i = 0; i < 100 && active_clients_.load() > 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

private:
    static std::string ToLower(std::string s) {
        for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        return s;
    }

    static void SendAll(int fd, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            sent += static_cast<size_t>(n);
        }
    }

    static void SendResponse(int fd, int status, const char* reason, const std::string& content_type,
                             const std::string& body, bool cors = true) {
        std::string out;
        out.reserve(256 + body.size());
        out += "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
        out += "Content-Type: " + content_type + "\r\n";
        out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        out += "Connection: close\r\n";
        out += "Cache-Control: no-store\r\n";
        if (cors) {
            out += "Access-Control-Allow-Origin: *\r\n";
            out += "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
            out += "Access-Control-Allow-Headers: Content-Type, X-Turn-Password\r\n";
        }
        out += "\r\n";
        out += body;
        SendAll(fd, out);
    }

    bool HandleClient(int fd) {
        timeval tv{8, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        std::string data;
        data.reserve(4096);
        char buf[4096];
        size_t header_end = std::string::npos;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (data.size() < 64 * 1024 && std::chrono::steady_clock::now() < deadline) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            data.append(buf, static_cast<size_t>(n));
            header_end = data.find("\r\n\r\n");
            if (header_end != std::string::npos) break;
        }
        if (header_end == std::string::npos) {
            SendResponse(fd, 400, "Bad Request", "text/plain", "bad request\n");
            return false;
        }
        std::string head = data.substr(0, header_end);
        size_t line_end = head.find("\r\n");
        std::string request_line = head.substr(0, line_end == std::string::npos ? head.size() : line_end);
        std::string method, path, query, version;
        {
            size_t p1 = request_line.find(' ');
            size_t p2 = p1 == std::string::npos ? std::string::npos : request_line.find(' ', p1 + 1);
            if (p1 == std::string::npos || p2 == std::string::npos) {
                SendResponse(fd, 400, "Bad Request", "text/plain", "bad request line\n");
                return false;
            }
            method = request_line.substr(0, p1);
            path = request_line.substr(p1 + 1, p2 - p1 - 1);
            version = request_line.substr(p2 + 1);
        }
        size_t qpos = path.find('?');
        if (qpos != std::string::npos) {
            query = path.substr(qpos + 1);
            path = path.substr(0, qpos);
        }

        size_t content_length = 0;
        std::string turn_pass_hdr;
        std::string ws_key_hdr;
        {
            size_t pos = line_end == std::string::npos ? head.size() : line_end + 2;
            while (pos < head.size()) {
                size_t eol = head.find("\r\n", pos);
                if (eol == std::string::npos) eol = head.size();
                std::string line = head.substr(pos, eol - pos);
                size_t colon = line.find(':');
                if (colon != std::string::npos) {
                    std::string key = ToLower(line.substr(0, colon));
                    std::string val = line.substr(colon + 1);
                    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
                    while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.pop_back();
                    if (key == "content-length") content_length = static_cast<size_t>(strtoull(val.c_str(), nullptr, 10));
                    else if (key == "x-turn-password") turn_pass_hdr = val;
                    else if (key == "sec-websocket-key") ws_key_hdr = val;
                }
                pos = eol + 2;
            }
        }
        if (method == "GET" && path == "/ws/graphics" && !ws_key_hdr.empty() && handlers_.on_ws_graphics) {
            timeval zero_tv{0, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &zero_tv, sizeof(zero_tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &zero_tv, sizeof(zero_tv));
            if (handlers_.on_ws_graphics(fd, ws_key_hdr, query)) {
                return true;
            }
            SendResponse(fd, 401, "Unauthorized", "text/plain", "unauthorized\n");
            return false;
        }
        if (content_length > 2 * 1024 * 1024) {
            SendResponse(fd, 413, "Payload Too Large", "text/plain", "offer too large\n");
            return false;
        }
        std::string body = data.substr(header_end + 4);
        while (body.size() < content_length && std::chrono::steady_clock::now() < deadline) {
            ssize_t n = recv(fd, buf, std::min(sizeof(buf), content_length - body.size()), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            body.append(buf, static_cast<size_t>(n));
        }
        if (body.size() > content_length) body.resize(content_length);

        if (method == "OPTIONS") {
            SendResponse(fd, 204, "No Content", "text/plain", "");
            return false;
        }
        if (method == "GET" && path == "/healthz") {
            std::string json = handlers_.on_status_json ? handlers_.on_status_json() : "{\"status\":\"ok\"}";
            SendResponse(fd, 200, "OK", "application/json", json);
            return false;
        }
        if (method == "GET" && (path == "/" || path == "/index.html")) {
            std::string html = handlers_.on_index_html ? handlers_.on_index_html() : "";
            if (html.empty()) {
                SendResponse(fd, 404, "Not Found", "text/plain", "index.html not found\n");
            } else {
                SendResponse(fd, 200, "OK", "text/html; charset=utf-8", html);
            }
            return false;
        }
        if (method == "POST" && path == "/offer") {
            if (!handlers_.on_offer) {
                SendResponse(fd, 500, "Internal Server Error", "text/plain", "no offer handler\n");
                return false;
            }
            if (body.find("v=0") == std::string::npos) {
                SendResponse(fd, 400, "Bad Request", "text/plain", "body must be an SDP offer\n");
                return false;
            }
            std::string error;
            std::string answer;
            try {
                answer = handlers_.on_offer(body, turn_pass_hdr, error);
            } catch (const std::exception& e) {
                error = e.what();
            } catch (...) {
                error = "unknown exception";
            }
            if (error == "unauthorized") {
                SendResponse(fd, 401, "Unauthorized", "text/plain", "invalid TURN password\n");
                return false;
            }
            if (answer.empty()) {
                SendResponse(fd, 500, "Internal Server Error", "text/plain",
                             "offer failed: " + (error.empty() ? std::string("unknown") : error) + "\n");
            } else {
                SendResponse(fd, 200, "OK", "application/sdp", answer);
            }
            return false;
        }
        SendResponse(fd, 404, "Not Found", "text/plain", "not found\n");
        return false;
    }

    void Loop() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            int ret = poll(&pfd, 1, 200);
            if (ret <= 0) continue;
            if (!(pfd.revents & POLLIN)) continue;
            sockaddr_in ca{};
            socklen_t clen = sizeof(ca);
            int cfd = accept4(listen_fd_, reinterpret_cast<sockaddr*>(&ca), &clen, SOCK_CLOEXEC);
            if (cfd < 0) continue;
            if (active_clients_.load() >= 8) {
                SendResponse(cfd, 503, "Service Unavailable", "text/plain", "too many concurrent requests\n");
                close(cfd);
                continue;
            }
            active_clients_.fetch_add(1);
            std::thread([this, cfd]() {
                bool took_fd = HandleClient(cfd);
                if (!took_fd) close(cfd);
                active_clients_.fetch_sub(1);
            }).detach();
        }
    }

    HttpHandlers handlers_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::atomic<int> active_clients_{0};
    std::thread thread_;
};

// ---------------------------------------------------------------------------
// Session + Agent
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// High-quality stateful windowed-sinc audio resampler (zero external deps).
// Handles arbitrary src_rate -> dst_rate (e.g. Android 44100 Hz -> Opus 48000 Hz)
// across packet boundaries with no clicks, pitch shift, or buffer underruns.
// ---------------------------------------------------------------------------
class StreamingResampler {
public:
    static constexpr int kHalfTaps = 8;        // 16-tap Blackman-windowed sinc
    static constexpr int kTaps = kHalfTaps * 2;
    static constexpr int kPhases = 256;

    StreamingResampler(int dst_rate, int dst_ch)
        : dst_rate_(dst_rate), dst_ch_(dst_ch) {}

    void Reset() {
        cur_src_rate_ = 0;
        hist_.clear();
        pos_ = 0.0;
        step_ = 1.0;
    }

    void Process(int src_rate, int src_ch, const int16_t* samples, size_t src_frames,
                 std::vector<int16_t>& out) {
        if (src_frames == 0 || src_rate <= 0 || src_ch <= 0) return;

        // Fast path: identical sample rate.
        if (src_rate == dst_rate_) {
            if (cur_src_rate_ != src_rate) {
                cur_src_rate_ = src_rate;
                hist_.clear();
                pos_ = 0.0;
            }
            if (src_ch == dst_ch_) {
                out.insert(out.end(), samples, samples + src_frames * static_cast<size_t>(dst_ch_));
            } else {
                out.reserve(out.size() + src_frames * static_cast<size_t>(dst_ch_));
                for (size_t f = 0; f < src_frames; ++f) {
                    for (int c = 0; c < dst_ch_; ++c) {
                        int sc = (c < src_ch) ? c : 0;
                        out.push_back(samples[f * static_cast<size_t>(src_ch) + static_cast<size_t>(sc)]);
                    }
                }
            }
            return;
        }

        if (cur_src_rate_ != src_rate) {
            Configure(src_rate);
        }

        const size_t ch = static_cast<size_t>(dst_ch_);
        const size_t prev_frames = hist_.size() / ch;
        hist_.resize((prev_frames + src_frames) * ch);
        float* dst_p = hist_.data() + prev_frames * ch;
        for (size_t f = 0; f < src_frames; ++f) {
            const int16_t* sp = samples + f * static_cast<size_t>(src_ch);
            for (int c = 0; c < dst_ch_; ++c) {
                int sc = (c < src_ch) ? c : 0;
                dst_p[f * ch + static_cast<size_t>(c)] = static_cast<float>(sp[sc]);
            }
        }

        const size_t total_frames = hist_.size() / ch;
        const size_t est_out = static_cast<size_t>(static_cast<double>(src_frames) / step_) + 4;
        out.reserve(out.size() + est_out * ch);

        while (pos_ + static_cast<double>(kHalfTaps) < static_cast<double>(total_frames)) {
            const size_t idx = static_cast<size_t>(pos_);
            const double frac = pos_ - static_cast<double>(idx);
            const double p_scaled = frac * static_cast<double>(kPhases);
            int p0 = static_cast<int>(p_scaled);
            if (p0 < 0) p0 = 0;
            if (p0 >= kPhases) p0 = kPhases - 1;
            const float alpha = static_cast<float>(p_scaled - static_cast<double>(p0));
            const float* w0 = table_.data() + static_cast<size_t>(p0) * kTaps;
            const float* w1 = table_.data() + static_cast<size_t>(p0 + 1) * kTaps;
            const size_t base = idx - static_cast<size_t>(kHalfTaps - 1);

            for (size_t c = 0; c < ch; ++c) {
                float acc0 = 0.0f;
                float acc1 = 0.0f;
                for (int t = 0; t < kTaps; ++t) {
                    const float s = hist_[(base + static_cast<size_t>(t)) * ch + c];
                    acc0 += s * w0[t];
                    acc1 += s * w1[t];
                }
                float v = acc0 + alpha * (acc1 - acc0);
                if (v > 32767.0f) v = 32767.0f;
                else if (v < -32768.0f) v = -32768.0f;
                out.push_back(static_cast<int16_t>(lrintf(v)));
            }
            pos_ += step_;
        }

        const size_t idx_after = static_cast<size_t>(pos_);
        if (idx_after > static_cast<size_t>(kHalfTaps - 1)) {
            const size_t consume = std::min(total_frames, idx_after - static_cast<size_t>(kHalfTaps - 1));
            hist_.erase(hist_.begin(), hist_.begin() + static_cast<ptrdiff_t>(consume * ch));
            pos_ -= static_cast<double>(consume);
        }
    }

private:
    void Configure(int src_rate) {
        cur_src_rate_ = src_rate;
        step_ = static_cast<double>(src_rate) / static_cast<double>(dst_rate_);
        const double cutoff = (dst_rate_ >= src_rate)
                                  ? 0.92
                                  : (0.92 * static_cast<double>(dst_rate_) / static_cast<double>(src_rate));
        // kPhases + 1 rows so linear interpolation between p0 and p0+1 is always valid.
        table_.assign(static_cast<size_t>(kPhases + 1) * kTaps, 0.0f);
        for (int p = 0; p <= kPhases; ++p) {
            const double frac = static_cast<double>(p) / static_cast<double>(kPhases);
            double sum = 0.0;
            double tmp[kTaps];
            for (int t = 0; t < kTaps; ++t) {
                const int k = t - (kHalfTaps - 1);  // -(kHalfTaps-1) .. +kHalfTaps
                const double x = static_cast<double>(k) - frac;
                const double arg = cutoff * x;
                const double sinc = (fabs(arg) < 1e-9) ? 1.0 : (sin(M_PI * arg) / (M_PI * arg));
                const double u = (x + static_cast<double>(kHalfTaps)) / static_cast<double>(kTaps);
                double win = 0.0;
                if (u >= 0.0 && u <= 1.0) {
                    win = 0.42 - 0.5 * cos(2.0 * M_PI * u) + 0.08 * cos(4.0 * M_PI * u);
                }
                tmp[t] = sinc * win;
                sum += tmp[t];
            }
            const double inv = (fabs(sum) > 1e-9) ? (1.0 / sum) : 1.0;
            float* row = table_.data() + static_cast<size_t>(p) * kTaps;
            for (int t = 0; t < kTaps; ++t) {
                row[t] = static_cast<float>(tmp[t] * inv);
            }
        }
        hist_.assign(static_cast<size_t>(kHalfTaps - 1) * static_cast<size_t>(dst_ch_), 0.0f);
        pos_ = static_cast<double>(kHalfTaps - 1);
    }

    int dst_rate_ = 48000;
    int dst_ch_ = 2;
    int cur_src_rate_ = 0;
    double step_ = 1.0;
    double pos_ = 0.0;
    std::vector<float> table_;
    std::vector<float> hist_;
};

struct Session {
    std::string id;
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::RtpPacketizationConfig> rtp_config;
    std::shared_ptr<rtc::RtcpSrReporter> sr_reporter;
    std::shared_ptr<rtc::Track> audio_track;
    std::shared_ptr<rtc::RtpPacketizationConfig> audio_rtp_config;
    std::shared_ptr<rtc::RtcpSrReporter> audio_sr_reporter;
    std::atomic<bool> track_open{false};
    std::atomic<bool> audio_track_open{false};
    std::atomic<bool> closed{false};
    std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_sr_time = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_audio_sr_time = std::chrono::steady_clock::now();
    uint32_t audio_rtp_timestamp = 0;
    bool audio_rtp_ts_init = false;
    std::atomic<uint64_t> frames_sent{0};
    std::atomic<uint64_t> audio_frames_sent{0};
    std::mutex audio_mutex;
    std::mutex dc_mutex;
    std::shared_ptr<rtc::DataChannel> dc;
    std::shared_ptr<rtc::DataChannel> layer_dc;
    std::shared_ptr<rtc::DataChannel> gles_dc;
};

class Agent {
public:
    explicit Agent(Config cfg) : cfg_(std::move(cfg)) {}

    ~Agent() { Shutdown(); }

    int Run() {
        rtc::InitLogger(g_log_level >= 2 ? rtc::LogLevel::Debug : rtc::LogLevel::Warning);

        // 1. Touch injector (non-fatal: video still works without it).
        bool uinput_ok = touch_.Init(cfg_.width, cfg_.height);
        if (!uinput_ok) {
            LOGW("continuing without /dev/uinput touch injection");
        }

        // 2. Prepare shared memory file (pre-created 0666 so the HWC running
        //    as Android's system user can open it inside /data/local/tmp).
        if (!OpenShm()) return 1;

        // 3. Notify socket (0666 so the HWC can sendto it).
        if (!OpenNotifySocket()) return 1;

        // 4. Wake pipe for signaling/layer/GLES events.
        if (pipe2(wake_pipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
            LOGE("pipe2 failed: %s", strerror(errno));
            return 1;
        }

        // 5. Pure WebGPU/WebGL2 mode: start GLES command stream relay and open
        //    HWC UI layer shared memory (no x264 / H.264 fallback).
        if (!gles_relay_.Start(cfg_.gles_sock_path, [](const std::string& m) { LOGI("%s", m.c_str()); })) {
            LOGW("gles_relay failed to bind %s", cfg_.gles_sock_path.c_str());
        } else {
            LOGI("gles_relay listening: %s", cfg_.gles_sock_path.c_str());
        }
        OpenLayerShm();

        // 6. Signals.
        signal(SIGPIPE, SIG_IGN);
        struct sigaction sa{};
        sa.sa_handler = &Agent::SignalHandler;
        sa.sa_flags = 0;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        g_agent_instance = this;

        // 7. HTTP signaling + high-speed WebSocket graphics (/ws/graphics).
        ws_hub_.SetCallbacks(
            [this](uint8_t ch, const uint8_t* data, size_t len) {
                if (ch == cpws::kChTouch && len >= sizeof(TouchPacket)) {
                    TouchPacket pkt;
                    pkt.type = data[0];
                    pkt.slot = data[1];
                    pkt.x = static_cast<uint16_t>(data[2] | (static_cast<uint16_t>(data[3]) << 8));
                    pkt.y = static_cast<uint16_t>(data[4] | (static_cast<uint16_t>(data[5]) << 8));
                    touch_.Inject(pkt);
                } else if (ch == cpws::kChGlesCaps) {
                    gles_relay_.OnRawBrowserCaps(data, len);
                } else if (ch == cpws::kChGlesAck) {
                    gles_relay_.OnRawBrowserAck(data, len);
                } else if (ch == cpws::kChResync) {
                    SendCachedLayerKeyframeWs();
                    layer_resync_requested_.store(true, std::memory_order_release);
                    gles_relay_.RequestBootstrap();
                    Wake();
                }
            },
            [this](bool connected) {
                if (connected) {
                    LOGI("WebSocket /ws/graphics connected (full TCP line-rate)");
                    gles_relay_.AttachDirectWs([this](uint8_t flags, const uint8_t* p, size_t n) -> bool {
                        std::vector<uint8_t> buf(1 + n);
                        buf[0] = flags;
                        if (n > 0) std::memcpy(buf.data() + 1, p, n);
                        return ws_hub_.SendBinary(cpws::kChGlesBatch, buf.data(), buf.size());
                    });
                    if (!gles_relay_.IsActive()) {
                        SendCachedLayerKeyframeWs();
                    }
                    layer_resync_requested_.store(true, std::memory_order_release);
                    Wake();
                } else {
                    LOGI("WebSocket /ws/graphics disconnected");
                    gles_relay_.DetachDirectWs();
                    touch_.ReleaseAll();
                }
            });

        HttpHandlers handlers;
        handlers.on_offer = [this](const std::string& offer, const std::string& turn_pass, std::string& err) {
            return HandleOffer(offer, turn_pass, err);
        };
        handlers.on_status_json = [this]() { return StatusJson(); };
        handlers.on_index_html = [this]() { return LoadIndexHtml(); };
        handlers.on_ws_graphics = [this](int fd, const std::string& ws_key, const std::string& query) -> bool {
            if (!DisabledValue(cfg_.turn_pass)) {
                std::string pass;
                size_t p = query.find("pass=");
                if (p != std::string::npos) {
                    size_t end = query.find('&', p + 5);
                    pass = query.substr(p + 5, end == std::string::npos ? std::string::npos : end - (p + 5));
                }
                if (pass != cfg_.turn_pass) return false;
            }
            ws_hub_.HandleUpgradedSocket(fd, ws_key);
            return true;
        };
        if (!http_.Start(cfg_.listen_addr, cfg_.http_port, std::move(handlers))) return 1;

        LOGI("agent running: shm=%s sock=%s", cfg_.shm_path.c_str(), cfg_.sock_path.c_str());

        audio_cfg_ = LoadAudioConfig();
        std::thread audio_thread;
        if (audio_cfg_.enabled) {
            audio_thread = std::thread([this]() { AudioLoop(); });
        }

        // 8. Event loop (blocks in poll(): zero CPU while the screen is idle).
        MainLoop();
        stop_.store(true);
        if (audio_thread.joinable()) audio_thread.join();
        Shutdown();
        return 0;
    }

private:
    static void SignalHandler(int) {
        if (g_agent_instance) g_agent_instance->stop_.store(true);
        if (g_agent_instance && g_agent_instance->wake_pipe_[1] >= 0) {
            uint8_t b = 1;
            ssize_t n = write(g_agent_instance->wake_pipe_[1], &b, 1);
            (void)n;
        }
    }

    void Wake() {
        if (wake_pipe_[1] >= 0) {
            uint8_t b = 1;
            ssize_t n = write(wake_pipe_[1], &b, 1);
            (void)n;
        }
    }

    // ---- shared memory ----------------------------------------------------
    static void EnsureParentDir(const std::string& file_path) {
        std::error_code ec;
        auto parent = std::filesystem::path(file_path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    }

    bool OpenShm() {
        EnsureParentDir(cfg_.shm_path);
        int fd = open(cfg_.shm_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0666);
        if (fd < 0) {
            LOGE("open shm %s failed: %s", cfg_.shm_path.c_str(), strerror(errno));
            return false;
        }
        fchmod(fd, 0666);
        const size_t initial_size = sizeof(hwcfast::ShmFrameHeader) +
                                    static_cast<size_t>(cfg_.width) * cfg_.height * 3 / 2;
        struct stat st{};
        if (fstat(fd, &st) == 0 && static_cast<size_t>(st.st_size) < initial_size) {
            (void)ftruncate(fd, static_cast<off_t>(initial_size));
        }
        if (!MapShmFd(fd, initial_size)) {
            close(fd);
            return false;
        }
        shm_w_ = cfg_.width;
        shm_h_ = cfg_.height;
        status_w_.store(shm_w_, std::memory_order_relaxed);
        status_h_.store(shm_h_, std::memory_order_relaxed);
        LOGI("shm mapped: %s (%dx%d, %zu bytes)", cfg_.shm_path.c_str(), shm_w_, shm_h_, shm_size_);
        return true;
    }

    bool MapShmFd(int fd, size_t size) {
        void* p = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            LOGE("mmap shm failed: %s", strerror(errno));
            return false;
        }
        if (shm_ptr_) munmap(shm_ptr_, shm_size_);
        if (shm_fd_ >= 0) close(shm_fd_);
        shm_fd_ = fd;
        shm_ptr_ = p;
        shm_size_ = size;
        hdr_ = reinterpret_cast<hwcfast::ShmFrameHeader*>(p);
        yuv_ = reinterpret_cast<uint8_t*>(p) + sizeof(hwcfast::ShmFrameHeader);
        return true;
    }

    // Re-open if the file was replaced, and follow geometry changes.
    void CheckShmStillValid() {
        if (shm_fd_ < 0) return;
        struct stat st_fd{}, st_path{};
        if (fstat(shm_fd_, &st_fd) != 0) return;
        if (stat(cfg_.shm_path.c_str(), &st_path) != 0) return;
        if (st_fd.st_ino != st_path.st_ino || st_fd.st_dev != st_path.st_dev) {
            LOGW("shm file replaced on disk, re-mapping");
            int fd = open(cfg_.shm_path.c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0) return;
            size_t size = static_cast<size_t>(std::max<off_t>(st_path.st_size, 0));
            if (size >= sizeof(hwcfast::ShmFrameHeader) &&
                size >= sizeof(hwcfast::ShmFrameHeader) + 64ull * 64ull * 3 / 2) {
                if (MapShmFd(fd, size)) {
                    LOGI("shm re-mapped (%zu bytes)", shm_size_);
                    (void)MaybeAdoptShmGeometry();
                } else {
                    close(fd);
                }
            } else {
                close(fd);
            }
        }
    }

    bool MaybeAdoptShmGeometry() {
        if (!hdr_) return false;
        uint32_t w = hdr_->width;
        uint32_t h = hdr_->height;
        if (w < 64 || h < 64 || w > 4096 || h > 4096) return false;
        if ((w & 1) || (h & 1)) return false;
        size_t need = sizeof(hwcfast::ShmFrameHeader) + static_cast<size_t>(w) * h * 3 / 2;
        if (static_cast<int>(w) == shm_w_ && static_cast<int>(h) == shm_h_ && shm_size_ >= need) return true;
        struct stat st{};
        if (shm_fd_ < 0 || fstat(shm_fd_, &st) != 0 || static_cast<size_t>(st.st_size) < need) {
            LOGW("HWC reports %ux%u but shm file is too small", w, h);
            return false;
        }
        int dupfd = dup(shm_fd_);
        if (dupfd < 0) return false;
        if (!MapShmFd(dupfd, need)) {
            close(dupfd);
            return false;
        }
        shm_w_ = static_cast<int>(w);
        shm_h_ = static_cast<int>(h);
        status_w_.store(shm_w_, std::memory_order_relaxed);
        status_h_.store(shm_h_, std::memory_order_relaxed);
        LOGI("HWC geometry: %dx%d", shm_w_, shm_h_);
        encoder_.Init(shm_w_, shm_h_, cfg_.fps, cfg_.bitrate_kbps);
        if (touch_.valid()) touch_.Init(shm_w_, shm_h_);
        return true;
    }

    bool CopyShmFrame(std::vector<uint8_t>& dst) {
        if (!hdr_ || !yuv_ || shm_w_ <= 0 || shm_h_ <= 0) return false;
        const size_t need = static_cast<size_t>(shm_w_) * static_cast<size_t>(shm_h_) * 3 / 2;
        if (shm_size_ < sizeof(hwcfast::ShmFrameHeader) + need) return false;
        dst.resize(need);
        for (int attempt = 0; attempt < 4; ++attempt) {
            uint64_t w1 = hdr_->write_seq.load(std::memory_order_acquire);
            if (w1 & 1ull) {
                std::this_thread::yield();
                continue;
            }
            memcpy(dst.data(), yuv_, need);
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t w2 = hdr_->write_seq.load(std::memory_order_acquire);
            if (w1 == w2) return true;
        }
        // Fallback: use the last copied buffer rather than dropping the frame.
        return true;
    }

    // ---- notify socket ----------------------------------------------------
    bool OpenNotifySocket() {
        EnsureParentDir(cfg_.sock_path);
        unlink(cfg_.sock_path.c_str());
        notify_fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (notify_fd_ < 0) {
            LOGE("notify socket() failed: %s", strerror(errno));
            return false;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (cfg_.sock_path.size() >= sizeof(addr.sun_path)) {
            LOGE("notify socket path too long: %s", cfg_.sock_path.c_str());
            return false;
        }
        strncpy(addr.sun_path, cfg_.sock_path.c_str(), sizeof(addr.sun_path) - 1);
        if (bind(notify_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            LOGE("bind %s failed: %s", cfg_.sock_path.c_str(), strerror(errno));
            return false;
        }
        chmod(cfg_.sock_path.c_str(), 0666);
        LOGI("notify socket bound: %s", cfg_.sock_path.c_str());
        return true;
    }

    // ---- HTTP handlers ----------------------------------------------------
    std::string LoadIndexHtml() {
        std::ifstream f(cfg_.index_path, std::ios::binary);
        if (!f) return "";
        std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return s;
    }

    std::string StatusJson() {
        uint64_t seq = status_seq_.load(std::memory_order_acquire);
        int w = status_w_.load(std::memory_order_relaxed);
        int h = status_h_.load(std::memory_order_relaxed);
        bool track_open = false;
        {
            std::lock_guard<std::mutex> lk(session_mutex_);
            if (session_) track_open = session_->track_open.load();
        }
        char buf[768];
        bool auth_required = !DisabledValue(cfg_.turn_pass);
        snprintf(buf, sizeof(buf),
                 "{\"status\":\"ok\",\"mode\":\"webgpu_webgl2\",\"seq\":%llu,\"width\":%d,\"height\":%d,"
                 "\"fps\":%d,\"frames_encoded\":0,\"frames_sent\":%llu,\"audio_frames_sent\":%llu,"
                 "\"gles_active\":%s,\"gles_frames\":%llu,\"gles_bytes\":%llu,\"gles_procs\":%zu,"
                 "\"gles_state_kb\":%zu,\"layer_frames\":%llu,\"layer_bytes\":%llu,"
                 "\"track_open\":%s,\"uinput\":%s,\"auth_required\":%s}",
                 static_cast<unsigned long long>(seq), w, h, cfg_.fps,
                 static_cast<unsigned long long>(frames_sent_.load()),
                 static_cast<unsigned long long>(audio_frames_sent_.load()),
                 gles_relay_.IsActive() ? "true" : "false",
                 static_cast<unsigned long long>(gles_relay_.framesTotal()),
                 static_cast<unsigned long long>(gles_relay_.bytesTotal()),
                 gles_relay_.activeProcs(),
                 gles_relay_.stateBytes() / 1024u,
                 static_cast<unsigned long long>(layer_frames_total_.load()),
                 static_cast<unsigned long long>(layer_bytes_total_.load()),
                 track_open ? "true" : "false",
                 touch_.valid() ? "true" : "false", auth_required ? "true" : "false");
        return std::string(buf);
    }

    // ---- ICE servers ------------------------------------------------------
    static bool DisabledValue(const std::string& v) {
        return v.empty() || v == "none" || v == "off" || v == "0" || v == "-";
    }

    rtc::Configuration BuildRtcConfig() {
        rtc::Configuration config;
        config.disableAutoNegotiation = true;
        if (!DisabledValue(cfg_.stun_url)) {
            try {
                config.iceServers.emplace_back(cfg_.stun_url);
            } catch (const std::exception& e) {
                LOGW("ignoring invalid STUN URL '%s': %s", cfg_.stun_url.c_str(), e.what());
            }
        }
        if (!DisabledValue(cfg_.turn_host) && !DisabledValue(cfg_.turn_pass)) {
            try {
                config.iceServers.emplace_back(cfg_.turn_host, static_cast<uint16_t>(cfg_.turn_port),
                                               cfg_.turn_user, cfg_.turn_pass,
                                               rtc::IceServer::RelayType::TurnUdp);
                config.iceServers.emplace_back(cfg_.turn_host, static_cast<uint16_t>(cfg_.turn_port),
                                               cfg_.turn_user, cfg_.turn_pass,
                                               rtc::IceServer::RelayType::TurnTcp);
            } catch (const std::exception& e) {
                LOGW("ignoring TURN config: %s", e.what());
            }
        }
        return config;
    }

    // Optional downlink audio config (PCM stream via Unix FIFO or datagram socket, Opus RTP).
    struct AudioConfig {
        std::string fifo_path;
        std::string sock_path;
        int sample_rate = 48000;
        int channels = 2;
        int bitrate_kbps = 96;
        int tone_hz = 0;
        bool enabled = false;
    };

    static AudioConfig LoadAudioConfig() {
        AudioConfig ac;
        const char* fifo = getenv("CLOUDPHONE_AUDIO_FIFO");
        if (fifo && *fifo) ac.fifo_path = fifo;
        const char* sock = getenv("CLOUDPHONE_AUDIO_SOCK");
        if (sock && *sock) ac.sock_path = sock;
        if (const char* v = getenv("CLOUDPHONE_AUDIO_RATE")) {
            int r = atoi(v);
            if (r == 8000 || r == 12000 || r == 16000 || r == 24000 || r == 48000) ac.sample_rate = r;
        }
        if (const char* v = getenv("CLOUDPHONE_AUDIO_CHANNELS")) {
            int c = atoi(v);
            if (c == 1 || c == 2) ac.channels = c;
        }
        if (const char* v = getenv("CLOUDPHONE_AUDIO_BITRATE")) {
            int b = atoi(v);
            if (b >= 16 && b <= 256) ac.bitrate_kbps = b;
        }
        if (const char* v = getenv("CLOUDPHONE_AUDIO_TONE_HZ")) {
            int hz = atoi(v);
            if (hz > 0 && hz < 20000) ac.tone_hz = hz;
        }
        ac.enabled = !ac.fifo_path.empty() || !ac.sock_path.empty() || ac.tone_hz > 0;
        return ac;
    }

    struct OfferAudio {
        std::string mid;
        int pt = -1;
        int clock_rate = 48000;
    };

    static bool ParseOfferAudio(const rtc::Description& desc, OfferAudio* out) {
        for (unsigned i = 0; i < desc.mediaCount(); ++i) {
            auto m = desc.media(i);
            auto* media_ptr = std::get_if<const rtc::Description::Media*>(&m);
            if (!media_ptr || !*media_ptr) continue;
            const rtc::Description::Media* media = *media_ptr;
            if (media->type() != "audio") continue;
            out->mid = media->mid();
            for (int pt : media->payloadTypes()) {
                auto* map = media->rtpMap(pt);
                if (!map) continue;
                if (ToLowerStr(map->format) == "opus") {
                    out->pt = pt;
                    out->clock_rate = map->clockRate > 0 ? map->clockRate : 48000;
                    return true;
                }
            }
        }
        return false;
    }

    struct OfferVideo {
        std::string mid;
        int pt = -1;
        std::string profile_level_id = "42e01f";
    };
    static std::string ToLowerStr(std::string s) {
        for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        return s;
    }

    static bool ParseOfferVideo(const rtc::Description& desc, OfferVideo* out) {
        for (unsigned i = 0; i < desc.mediaCount(); ++i) {
            auto m = desc.media(i);
            auto* media_ptr = std::get_if<const rtc::Description::Media*>(&m);
            if (!media_ptr || !*media_ptr) continue;
            const rtc::Description::Media* media = *media_ptr;
            if (media->type() != "video") continue;
            out->mid = media->mid();
            int fallback_pt = -1;
            std::string fallback_profile = "42e01f";
            int chosen_pt = -1;
            std::string chosen_profile = "42e01f";
            for (int pt : media->payloadTypes()) {
                auto* map = media->rtpMap(pt);
                if (!map) continue;
                if (ToLowerStr(map->format) != "h264") continue;
                if (map->clockRate != 90000) continue;
                std::string profile = "42e01f";
                bool pkt_mode_1 = false;
                for (const auto& f : map->fmtps) {
                    std::string lower = ToLowerStr(f);
                    size_t pos = lower.find("profile-level-id=");
                    if (pos != std::string::npos && pos + 17 + 6 <= lower.size()) {
                        profile = lower.substr(pos + 17, 6);
                    }
                    if (lower.find("packetization-mode=1") != std::string::npos) pkt_mode_1 = true;
                }
                if (fallback_pt < 0) {
                    fallback_pt = pt;
                    fallback_profile = profile;
                }
                if (pkt_mode_1 && profile == "42e01f") {
                    chosen_pt = pt;
                    chosen_profile = profile;
                    break;
                }
                if (pkt_mode_1 && chosen_pt < 0) {
                    chosen_pt = pt;
                    chosen_profile = profile;
                }
            }
            if (chosen_pt < 0) {
                chosen_pt = fallback_pt;
                chosen_profile = fallback_profile;
            }
            if (chosen_pt < 0) return false;
            out->pt = chosen_pt;
            out->profile_level_id = chosen_profile;
            return true;
        }
        return false;
    }

    std::shared_ptr<Session> CurrentSession() {
        std::lock_guard<std::mutex> lk(session_mutex_);
        return session_;
    }

    void WakeMain() {
        if (wake_pipe_[1] >= 0) {
            uint8_t b = 1;
            ssize_t n = write(wake_pipe_[1], &b, 1);
            (void)n;
        }
    }

    void ReplaceSession(const std::shared_ptr<Session>& sess) {
        std::shared_ptr<Session> old;
        {
            std::lock_guard<std::mutex> lk(session_mutex_);
            old = std::move(session_);
            session_ = sess;
        }
        if (old && old != sess) {
            old->closed.store(true);
            old->track_open.store(false);
            touch_.ReleaseAll();
            try {
                if (old->pc) old->pc->close();
            } catch (const std::exception& e) {
                LOGW("closing old peer connection: %s", e.what());
            } catch (...) {
            }
        }
    }

    // Full signaling handshake: SDP offer -> libdatachannel answer with ICE
    // candidates gathered (non-trickle POST /offer).
    std::string HandleOffer(const std::string& offer_sdp, const std::string& turn_pass, std::string& error) {
        if (!DisabledValue(cfg_.turn_pass) && turn_pass != cfg_.turn_pass) {
            error = "unauthorized";
            return "";
        }
        try {
            rtc::Description offer(offer_sdp, "offer");
            OfferVideo ov;
            if (!ParseOfferVideo(offer, &ov)) {
                error = "offer has no H.264 video media section";
                return "";
            }
            LOGI("offer: video mid=%s payloadType=%d profile=%s", ov.mid.c_str(), ov.pt,
                 ov.profile_level_id.c_str());

            rtc::Configuration config = BuildRtcConfig();
            auto pc = std::make_shared<rtc::PeerConnection>(config);
            auto sess = std::make_shared<Session>();
            sess->pc = pc;

            std::random_device rd;
            std::mt19937 gen(rd());
            uint32_t ssrc = gen();
            if (ssrc == 0) ssrc = 0x12345678u;
            char cname[64];
            snprintf(cname, sizeof(cname), "cp-%08x", ssrc);
            char sess_id[64];
            snprintf(sess_id, sizeof(sess_id), "sess-%08x", ssrc);
            sess->id = sess_id;
            const std::string msid = "cloudphone";
            const std::string track_id = "video0";
            std::weak_ptr<Session> weak_sess = sess;

            pc->onStateChange([this, weak_sess, id = sess->id](rtc::PeerConnection::State state) {
                const char* s = "?";
                switch (state) {
                    case rtc::PeerConnection::State::New: s = "New"; break;
                    case rtc::PeerConnection::State::Connecting: s = "Connecting"; break;
                    case rtc::PeerConnection::State::Connected: s = "Connected"; break;
                    case rtc::PeerConnection::State::Disconnected: s = "Disconnected"; break;
                    case rtc::PeerConnection::State::Failed: s = "Failed"; break;
                    case rtc::PeerConnection::State::Closed: s = "Closed"; break;
                }
                LOGI("[%s] PeerConnection state: %s", id.c_str(), s);
                if (auto s_ptr = weak_sess.lock()) {
                    if (state == rtc::PeerConnection::State::Failed ||
                        state == rtc::PeerConnection::State::Closed ||
                        state == rtc::PeerConnection::State::Disconnected) {
                        s_ptr->track_open.store(false);
                        touch_.ReleaseAll();
                    }
                }
            });
            pc->onGatheringStateChange([id = sess->id](rtc::PeerConnection::GatheringState state) {
                LOGD("[%s] ICE gathering state: %d", id.c_str(), static_cast<int>(state));
            });
            pc->onDataChannel([this, weak_sess](std::shared_ptr<rtc::DataChannel> dc) {
                auto sess = weak_sess.lock();
                if (!sess || sess->closed.load()) return;
                const std::string label = dc->label();
                LOGI("[%s] DataChannel opened by browser: label=%s", sess->id.c_str(),
                     label.c_str());

                if (label == "layers") {
                    {
                        std::lock_guard<std::mutex> lk(sess->dc_mutex);
                        sess->layer_dc = dc;
                    }
                    dc->setBufferedAmountLowThreshold(256 * 1024);
                    dc->onBufferedAmountLow([this]() { Wake(); });
                    dc->onOpen([this]() {
                        layer_resync_requested_.store(true, std::memory_order_release);
                        Wake();
                    });
                    dc->onClosed([this, weak_sess]() {
                        if (auto s = weak_sess.lock()) {
                            LOGI("[%s] DataChannel closed: layers", s->id.c_str());
                            std::lock_guard<std::mutex> lk(s->dc_mutex);
                            s->layer_dc.reset();
                        }
                    });
                    dc->onMessage([this](rtc::message_variant data) {
                        if (auto* txt = std::get_if<std::string>(&data)) {
                            if (*txt == "resync") {
                                layer_resync_requested_.store(true, std::memory_order_release);
                                Wake();
                            }
                        }
                    });
                    if (dc->isOpen()) {
                        layer_resync_requested_.store(true, std::memory_order_release);
                        Wake();
                    }
                    return;
                }

                if (label == "gles") {
                    {
                        std::lock_guard<std::mutex> lk(sess->dc_mutex);
                        sess->gles_dc = dc;
                    }
                    std::weak_ptr<rtc::DataChannel> wdc = dc;
                    auto attach = [this, wdc]() {
                        gles_relay_.AttachBrowserChannel(
                            [wdc](const uint8_t* ptr, size_t len) -> bool {
                                auto ch = wdc.lock();
                                if (!ch || !ch->isOpen() || ch->isClosed()) return false;
                                try {
                                    ch->send(reinterpret_cast<const rtc::byte*>(ptr), len);
                                    return true;
                                } catch (...) {
                                    return false;
                                }
                            },
                            [wdc]() -> uint64_t {
                                auto ch = wdc.lock();
                                return ch ? ch->bufferedAmount() : 0;
                            });
                    };
                    dc->onOpen([attach]() { attach(); });
                    dc->onClosed([this, weak_sess]() {
                        gles_relay_.DetachBrowserChannel();
                        if (auto s = weak_sess.lock()) {
                            LOGI("[%s] DataChannel closed: gles", s->id.c_str());
                            std::lock_guard<std::mutex> lk(s->dc_mutex);
                            s->gles_dc.reset();
                        }
                        layer_resync_requested_.store(true, std::memory_order_release);
                        Wake();
                    });
                    dc->onMessage([this](rtc::message_variant data) {
                        if (auto* bin = std::get_if<rtc::binary>(&data)) {
                            gles_relay_.OnBrowserMessage(
                                reinterpret_cast<const uint8_t*>(bin->data()), bin->size());
                        }
                    });
                    if (dc->isOpen()) attach();
                    return;
                }

                // Default: "touch" DataChannel
                {
                    std::lock_guard<std::mutex> lk(sess->dc_mutex);
                    sess->dc = dc;
                }
                dc->onClosed([this, weak_sess, label]() {
                    if (auto s = weak_sess.lock()) {
                        LOGI("[%s] DataChannel closed: %s", s->id.c_str(), label.c_str());
                        std::lock_guard<std::mutex> lk(s->dc_mutex);
                        s->dc.reset();
                    }
                    touch_.ReleaseAll();
                });
                dc->onMessage([this, weak_sess](rtc::message_variant data) {
                    auto s = weak_sess.lock();
                    if (!s || s->closed.load()) return;
                    auto* bin = std::get_if<rtc::binary>(&data);
                    if (!bin || bin->size() < sizeof(TouchPacket)) return;
                    const uint8_t* b = reinterpret_cast<const uint8_t*>(bin->data());
                    TouchPacket pkt;
                    pkt.type = b[0];
                    pkt.slot = b[1];
                    pkt.x = static_cast<uint16_t>(b[2] | (static_cast<uint16_t>(b[3]) << 8));
                    pkt.y = static_cast<uint16_t>(b[4] | (static_cast<uint16_t>(b[5]) << 8));
                    LOGD("touch packet: type=%u slot=%u x=%u y=%u", pkt.type, pkt.slot, pkt.x, pkt.y);
                    touch_.Inject(pkt);
                });
            });

            // Apply the browser offer first so libdatachannel creates the
            // incoming track with the right mid; addTrack() with the same mid
            // then replaces its description with our send-only H.264 one.
            pc->setRemoteDescription(offer);

            rtc::Description::Video video(ov.mid, rtc::Description::Direction::SendOnly);
            std::string profile = "profile-level-id=" + ov.profile_level_id +
                                  ";packetization-mode=1;level-asymmetry-allowed=1";
            video.addH264Codec(ov.pt, profile);
            video.addSSRC(ssrc, cname, msid, track_id);
            auto track = pc->addTrack(video);

            auto rtp_config = std::make_shared<rtc::RtpPacketizationConfig>(
                ssrc, cname, static_cast<uint8_t>(ov.pt), rtc::H264RtpPacketizer::defaultClockRate);
            auto packetizer = std::make_shared<rtc::H264RtpPacketizer>(
                rtc::NalUnit::Separator::StartSequence, rtp_config);
            auto sr_reporter = std::make_shared<rtc::RtcpSrReporter>(rtp_config);
            packetizer->addToChain(sr_reporter);
            packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
            packetizer->addToChain(std::make_shared<rtc::PliHandler>([this]() {
                LOGD("PLI/FIR received from browser -> forcing IDR");
                force_idr_.store(true);
                WakeMain();
            }));
            track->setMediaHandler(packetizer);
            track->onOpen([this, weak_sess]() {
                auto s = weak_sess.lock();
                if (!s) return;
                LOGI("[%s] video track open (DTLS/SRTP ready) -> forcing IDR", s->id.c_str());
                force_idr_.store(true);
                WakeMain();
            });
            track->onClosed([weak_sess]() {
                if (auto s = weak_sess.lock()) {
                    s->track_open.store(false);
                    LOGI("[%s] video track closed", s->id.c_str());
                }
            });

            sess->track = track;
            sess->rtp_config = rtp_config;
            sess->sr_reporter = sr_reporter;

            OfferAudio oa;
            if (ParseOfferAudio(offer, &oa)) {
                const uint32_t audio_ssrc = ssrc ^ 0x01000000u;
                rtc::Description::Audio audio(oa.mid, rtc::Description::Direction::SendOnly);
                audio.addOpusCodec(oa.pt);
                audio.addSSRC(audio_ssrc, cname, msid, "audio0");
                auto audio_track = pc->addTrack(audio);
                auto audio_rtp_cfg = std::make_shared<rtc::RtpPacketizationConfig>(
                    audio_ssrc, cname, static_cast<uint8_t>(oa.pt),
                    rtc::OpusRtpPacketizer::DefaultClockRate);
                auto audio_pkt = std::make_shared<rtc::OpusRtpPacketizer>(audio_rtp_cfg);
                auto audio_sr = std::make_shared<rtc::RtcpSrReporter>(audio_rtp_cfg);
                audio_pkt->addToChain(audio_sr);
                audio_track->setMediaHandler(audio_pkt);
                audio_track->onOpen([weak_sess]() {
                    if (auto s = weak_sess.lock()) {
                        s->audio_track_open.store(true);
                        LOGI("[%s] audio track open (Opus/SRTP ready)", s->id.c_str());
                    }
                });
                audio_track->onClosed([weak_sess]() {
                    if (auto s = weak_sess.lock()) {
                        s->audio_track_open.store(false);
                        LOGI("[%s] audio track closed", s->id.c_str());
                    }
                });
                sess->audio_track = audio_track;
                sess->audio_rtp_config = audio_rtp_cfg;
                sess->audio_sr_reporter = audio_sr;
            }

            sess->start_time = std::chrono::steady_clock::now();
            sess->last_sr_time = sess->start_time;
            sess->last_audio_sr_time = sess->start_time;

            pc->setLocalDescription(rtc::Description::Type::Answer);

            // Non-trickle signaling: wait for ICE gathering so the answer SDP
            // contains every host/srflx/relay candidate.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
            while (pc->gatheringState() != rtc::PeerConnection::GatheringState::Complete &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (pc->gatheringState() != rtc::PeerConnection::GatheringState::Complete) {
                LOGW("[%s] ICE gathering timeout; returning partial answer", sess->id.c_str());
            }
            auto local = pc->localDescription();
            if (!local) {
                error = "no local description";
                return "";
            }
            std::string answer = std::string(*local);
            ReplaceSession(sess);
            force_idr_.store(true);
            WakeMain();
            LOGI("[%s] answer ready (%zu bytes), gathering=%d", sess->id.c_str(), answer.size(),
                 static_cast<int>(pc->gatheringState()));
            return answer;
        } catch (const std::exception& e) {
            error = e.what();
            LOGE("HandleOffer exception: %s", error.c_str());
            return "";
        } catch (...) {
            error = "unknown exception";
            return "";
        }
    }

    // ---- encoding / sending ----------------------------------------------
    bool SendEncodedFrame(const std::shared_ptr<Session>& sess, const std::vector<uint8_t>& data) {
        if (!sess || !sess->track || data.empty()) return false;
        if (!sess->track->isOpen()) {
            sess->track_open.store(false);
            return false;
        }
        // VFR-safe RTP timestamp from wall clock (90 kHz).
        auto now = std::chrono::steady_clock::now();
        int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now - sess->start_time).count();
        uint64_t ticks = static_cast<uint64_t>(us) * 9 / 100;  // 90 ticks per millisecond
        sess->rtp_config->timestamp =
            static_cast<uint32_t>(sess->rtp_config->startTimestamp + ticks);

        auto since_sr = std::chrono::duration_cast<std::chrono::milliseconds>(now - sess->last_sr_time).count();
        if (since_sr >= 1000) {
            sess->sr_reporter->setNeedsToReport();
            sess->last_sr_time = now;
        }
        try {
            if (sess->track->send(reinterpret_cast<const rtc::byte*>(data.data()), data.size())) {
                sess->frames_sent.fetch_add(1);
                frames_sent_.fetch_add(1);
                if (!sess->track_open.exchange(true)) {
                    LOGI("[%s] first RTP frame sent (%zu bytes, IDR path active)", sess->id.c_str(),
                         data.size());
                }
                return true;
            }
        } catch (const std::exception& e) {
            LOGW("[%s] track send failed: %s", sess->id.c_str(), e.what());
        }
        return false;
    }

    void DrainFd(int fd) {
        uint8_t buf[256];
        while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {
        }
    }

    void DrainPipe(int fd) {
        uint8_t buf[64];
        while (read(fd, buf, sizeof(buf)) > 0) {
        }
    }

    void CloseLayerShm() {
        if (layer_shm_ptr_ && layer_shm_ptr_ != MAP_FAILED) {
            munmap(layer_shm_ptr_, layer_shm_size_);
        }
        layer_shm_ptr_ = nullptr;
        layer_ctrl_ = nullptr;
        layer_shm_size_ = 0;
        if (layer_shm_fd_ >= 0) {
            close(layer_shm_fd_);
            layer_shm_fd_ = -1;
        }
    }

    bool OpenLayerShm() {
        CloseLayerShm();
        int fd = open(cfg_.layer_shm_path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(cpcr::kCtrlBytes)) {
            close(fd);
            return false;
        }
        void* p = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            close(fd);
            return false;
        }
        auto* ctrl = reinterpret_cast<cpcr::LayerShmControl*>(p);
        if (ctrl->magic.load(std::memory_order_acquire) != cpcr::kLayShmMagic ||
            ctrl->version.load(std::memory_order_relaxed) != cpcr::kLayShmVersion) {
            munmap(p, static_cast<size_t>(st.st_size));
            close(fd);
            return false;
        }
        layer_shm_fd_ = fd;
        layer_shm_ptr_ = static_cast<uint8_t*>(p);
        layer_shm_size_ = static_cast<size_t>(st.st_size);
        layer_ctrl_ = ctrl;
        layer_ctrl_->compose_mode.store(1, std::memory_order_release);
        LOGI("LayerShm attached: %s (%ux%u, %u slots)", cfg_.layer_shm_path.c_str(),
             ctrl->width.load(), ctrl->height.load(), ctrl->slot_count.load());
        return true;
    }

    void SendCachedLayerKeyframeWs() {
        std::vector<uint8_t> snap;
        {
            std::lock_guard<std::mutex> lk(kf_mu_);
            snap = last_layer_keyframe_;
        }
        if (!snap.empty() && ws_hub_.IsConnected()) {
            ws_hub_.SendBinary(cpws::kChLayerFrame, snap.data(), snap.size());
        }
    }

    void PumpLayerFrame(const std::shared_ptr<Session>& sess, uint64_t& last_layer_seq,
                        bool& sent_any_layer) {
        if (!layer_ctrl_) return;

        // Keep HWC in client-layer mode (never H.264)
        layer_ctrl_->compose_mode.store(1, std::memory_order_release);

        if (layer_resync_requested_.exchange(false, std::memory_order_acq_rel)) {
            layer_ctrl_->resync_request.store(1, std::memory_order_release);
            sent_any_layer = false;
        }

        const bool ws_open = ws_hub_.IsConnected();
        std::shared_ptr<rtc::DataChannel> ldc;
        if (!ws_open && sess && !sess->closed.load()) {
            std::lock_guard<std::mutex> lk(sess->dc_mutex);
            ldc = sess->layer_dc;
            if (ldc && (!ldc->isOpen() || ldc->isClosed())) ldc.reset();
        }

        const uint64_t wseq = layer_ctrl_->write_seq.load(std::memory_order_acquire);
        if (wseq == 0) return;
        if (sent_any_layer && wseq == last_layer_seq) return;

        const uint32_t slot_sz = layer_ctrl_->slot_size.load(std::memory_order_relaxed);
        const uint32_t slot_cnt = layer_ctrl_->slot_count.load(std::memory_order_relaxed);
        if (slot_sz <= cpcr::kSlotHeaderBytes || slot_cnt == 0) return;

        const uint32_t idx = static_cast<uint32_t>((wseq - 1) % slot_cnt);
        const size_t off = cpcr::layerSlotOffset(idx, slot_sz);
        if (off + slot_sz > layer_shm_size_) return;

        const uint8_t* slot_ptr = layer_shm_ptr_ + off;
        const auto* shdr = reinterpret_cast<const cpcr::LayerSlotHeader*>(slot_ptr);
        if (shdr->seq.load(std::memory_order_acquire) != wseq) return;

        const uint32_t plen = shdr->payload_bytes;
        if (plen < sizeof(cpcr::SceneHeader) || plen > slot_sz - cpcr::kSlotHeaderBytes) return;

        layer_tx_buf_.resize(plen);
        std::memcpy(layer_tx_buf_.data(), slot_ptr + cpcr::kSlotHeaderBytes, plen);
        if (shdr->seq.load(std::memory_order_acquire) != wseq) return;

        cpcr::SceneHeader sh{};
        std::memcpy(&sh, layer_tx_buf_.data(), sizeof(sh));
        if ((sh.flags & cpcr::kSceneFlagKeyframe) && sh.layer_count > 0) {
            std::lock_guard<std::mutex> lk(kf_mu_);
            last_layer_keyframe_ = layer_tx_buf_;
        }

        if (ws_open) {
            if (!ws_hub_.SendBinary(cpws::kChLayerFrame, layer_tx_buf_.data(), plen)) return;
        } else if (ldc) {
            if (ldc->bufferedAmount() > 4u * 1024u * 1024u) return;
            size_t pos = 0;
            const uint32_t fseq = static_cast<uint32_t>(wseq & 0xFFFFFFFFu);
            while (pos < plen) {
                const size_t n = std::min<size_t>(cpcr::kChunkMaxPayload, plen - pos);
                cpcr::DcChunkHeader ch{};
                ch.type = cpcr::kDcMsgFrameChunk;
                ch.flags = 0;
                if (pos == 0) ch.flags |= cpcr::kDcFlagFirst;
                if (pos + n >= plen) ch.flags |= cpcr::kDcFlagLast;
                ch.frame_seq = fseq;

                layer_chunk_buf_.resize(sizeof(ch) + n);
                std::memcpy(layer_chunk_buf_.data(), &ch, sizeof(ch));
                std::memcpy(layer_chunk_buf_.data() + sizeof(ch), layer_tx_buf_.data() + pos, n);
                try {
                    ldc->send(reinterpret_cast<const rtc::byte*>(layer_chunk_buf_.data()),
                              layer_chunk_buf_.size());
                } catch (...) {
                    return;
                }
                pos += n;
            }
        } else {
            last_layer_seq = wseq;
            return;
        }

        last_layer_seq = wseq;
        sent_any_layer = true;
        status_seq_.store(wseq, std::memory_order_release);
        layer_frames_total_.fetch_add(1, std::memory_order_relaxed);
        layer_bytes_total_.fetch_add(plen, std::memory_order_relaxed);
        frames_sent_.fetch_add(1, std::memory_order_relaxed);
    }

    void MainLoop() {
        uint64_t last_layer_seq = 0;
        bool sent_any_layer = false;
        bool prev_gles_active = false;
        auto last_housekeeping = std::chrono::steady_clock::now();

        while (!stop_.load()) {
            pollfd pfds[2];
            pfds[0] = {notify_fd_, POLLIN, 0};
            pfds[1] = {wake_pipe_[0], POLLIN, 0};
            int ret = poll(pfds, 2, 100);
            if (stop_.load()) break;
            if (ret > 0) {
                if (pfds[0].revents & POLLIN) DrainFd(notify_fd_);
                if (pfds[1].revents & POLLIN) DrainPipe(wake_pipe_[0]);
            }

            auto now = std::chrono::steady_clock::now();
            if (now - last_housekeeping > std::chrono::seconds(1)) {
                last_housekeeping = now;
                CheckShmStillValid();
                if (!layer_ctrl_) OpenLayerShm();
                if (layer_ctrl_) {
                    int lw = static_cast<int>(layer_ctrl_->width.load(std::memory_order_relaxed));
                    int lh = static_cast<int>(layer_ctrl_->height.load(std::memory_order_relaxed));
                    if (lw > 0 && lh > 0 &&
                        (lw != status_w_.load(std::memory_order_relaxed) ||
                         lh != status_h_.load(std::memory_order_relaxed))) {
                        status_w_.store(lw, std::memory_order_relaxed);
                        status_h_.store(lh, std::memory_order_relaxed);
                        touch_.Init(lw, lh);
                    }
                }
                touch_.EnsureNodeAlive();
            }

            // Pure WebGPU/WebGL2 mode: zero x264 / zero H.264 fallback.
            const bool gles_active = gles_relay_.IsActive();
            if (prev_gles_active && !gles_active) {
                SendCachedLayerKeyframeWs();
                layer_resync_requested_.store(true, std::memory_order_release);
            }
            prev_gles_active = gles_active;

            auto sess = CurrentSession();
            if (!gles_active) {
                PumpLayerFrame(sess, last_layer_seq, sent_any_layer);
            }
        }
    }

    void AudioLoop() {
#ifndef HAVE_OPUS
        LOGW("audio enabled in config, but agent was built without HAVE_OPUS");
        return;
#else
        const int rate = audio_cfg_.sample_rate;
        const int ch = audio_cfg_.channels;
        const int frame_samples = rate / 50;  // 20ms
        int err = OPUS_OK;
        OpusEncoder* enc = opus_encoder_create(rate, ch, OPUS_APPLICATION_AUDIO, &err);
        if (!enc || err != OPUS_OK) {
            LOGE("opus_encoder_create failed: %d", err);
            return;
        }
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(audio_cfg_.bitrate_kbps * 1000));
        opus_encoder_ctl(enc, OPUS_SET_VBR(1));
        opus_encoder_ctl(enc, OPUS_SET_VBR_CONSTRAINT(1));
        opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));
        opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
        LOGI("AudioLoop started: fifo=%s rate=%d ch=%d bitrate=%dk tone_hz=%d",
             audio_cfg_.fifo_path.c_str(), rate, ch, audio_cfg_.bitrate_kbps, audio_cfg_.tone_hz);

        int fifo_fd = -1;
        if (!audio_cfg_.fifo_path.empty()) {
            fifo_fd = open(audio_cfg_.fifo_path.c_str(), O_RDONLY | O_NONBLOCK);
            if (fifo_fd < 0) {
                LOGW("audio fifo open(%s) deferred: %s", audio_cfg_.fifo_path.c_str(), strerror(errno));
            }
        }

        int sock_fd = -1;
        if (!audio_cfg_.sock_path.empty()) {
            sock_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (sock_fd < 0) {
                LOGW("audio sock create(%s) failed: %s", audio_cfg_.sock_path.c_str(), strerror(errno));
            } else {
                int rcvbuf = 262144;
                setsockopt(sock_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
                unlink(audio_cfg_.sock_path.c_str());
                sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                if (audio_cfg_.sock_path.size() < sizeof(addr.sun_path)) {
                    strncpy(addr.sun_path, audio_cfg_.sock_path.c_str(), sizeof(addr.sun_path) - 1);
                    if (bind(sock_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
                        LOGW("audio sock bind(%s) failed: %s", audio_cfg_.sock_path.c_str(), strerror(errno));
                        close(sock_fd);
                        sock_fd = -1;
                    } else {
                        chmod(audio_cfg_.sock_path.c_str(), 0666);
                        LOGI("audio tap socket bound: %s", audio_cfg_.sock_path.c_str());
                    }
                } else {
                    LOGW("audio sock path too long: %s", audio_cfg_.sock_path.c_str());
                    close(sock_fd);
                    sock_fd = -1;
                }
            }
        }

        const size_t need_samples = static_cast<size_t>(frame_samples) * static_cast<size_t>(ch);
        // 40 ms pre-buffer absorbs Android HAL write jitter (+/-8 ms) without
        // underruns; 160 ms cap keeps A/V latency tight.
        const size_t prebuf_samples = need_samples * 2;
        const size_t max_buf_samples = need_samples * 8;
        std::vector<int16_t> pcm_ring;
        pcm_ring.reserve(max_buf_samples * 2);
        StreamingResampler resampler(rate, ch);
        std::vector<uint8_t> dgram_buf(65536);
        uint64_t last_tap_seq = 0;
        int logged_src_rate = 0;
        int logged_src_ch = 0;
        bool audio_playing = false;
        uint64_t underrun_count = 0;

        std::vector<int16_t> pcm(need_samples, 0);
        std::vector<uint8_t> opus_buf(4096);
        double phase = 0.0;
        const auto frame_dur = std::chrono::milliseconds(20);
        const uint32_t rtp_step = static_cast<uint32_t>(frame_samples) * (48000u / static_cast<uint32_t>(rate));
        auto next_tick = std::chrono::steady_clock::now();

        while (!stop_.load()) {
            auto loop_now = std::chrono::steady_clock::now();
            if (next_tick < loop_now - std::chrono::milliseconds(100)) {
                next_tick = loop_now;
            }
            next_tick += frame_dur;
            std::fill(pcm.begin(), pcm.end(), 0);

            auto sess = CurrentSession();
            const bool audio_active =
                sess && sess->audio_track && sess->audio_track->isOpen() && !sess->closed.load();

            if (sock_fd >= 0) {
                if (!audio_active) {
                    // No viewer connected: drain socket cheaply without resampling.
                    while (!stop_.load()) {
                        ssize_t n = recvfrom(sock_fd, dgram_buf.data(), dgram_buf.size(), MSG_DONTWAIT, nullptr, nullptr);
                        if (n <= 0) break;
                    }
                    if (!pcm_ring.empty() || audio_playing) {
                        pcm_ring.clear();
                        resampler.Reset();
                        audio_playing = false;
                        last_tap_seq = 0;
                    }
                } else {
                    while (!stop_.load()) {
                        ssize_t n = recvfrom(sock_fd, dgram_buf.data(), dgram_buf.size(), MSG_DONTWAIT, nullptr, nullptr);
                        if (n <= 0) break;
                        if (static_cast<size_t>(n) < sizeof(audiotap::AudioPacketHeader)) continue;
                        audiotap::AudioPacketHeader hdr{};
                        memcpy(&hdr, dgram_buf.data(), sizeof(hdr));
                        if (hdr.magic != audiotap::kAudioTapMagic || hdr.version != audiotap::kAudioTapVersion || hdr.format != 1) continue;
                        const size_t avail = static_cast<size_t>(n) - sizeof(hdr);
                        const size_t payload = std::min(static_cast<size_t>(hdr.payload_bytes), avail);
                        if (hdr.seq != 0 && last_tap_seq != 0 && hdr.seq > last_tap_seq + 1) {
                            LOGW("audio tap dropped %llu packets", static_cast<unsigned long long>(hdr.seq - last_tap_seq - 1));
                        }
                        last_tap_seq = hdr.seq;
                        const int16_t* samples = reinterpret_cast<const int16_t*>(dgram_buf.data() + sizeof(hdr));
                        const size_t sample_count = payload / sizeof(int16_t);
                        const int src_ch = hdr.channels > 0 ? hdr.channels : ch;
                        const int src_rate = hdr.sample_rate > 0 ? static_cast<int>(hdr.sample_rate) : rate;
                        if (src_ch < 1 || src_ch > 8 || src_rate < 8000 || src_rate > 192000) continue;
                        const size_t src_frames = sample_count / static_cast<size_t>(src_ch);
                        if (src_frames == 0) continue;
                        if (src_rate != logged_src_rate || src_ch != logged_src_ch) {
                            logged_src_rate = src_rate;
                            logged_src_ch = src_ch;
                            LOGI("audio tap input: %dHz/%dch -> opus %dHz/%dch (%s)",
                                 src_rate, src_ch, rate, ch,
                                 src_rate == rate ? "passthrough" : "windowed-sinc resampler");
                        }
                        resampler.Process(src_rate, src_ch, samples, src_frames, pcm_ring);
                        if (pcm_ring.size() > max_buf_samples) {
                            // Keep alignment to whole frames (ch samples per frame).
                            size_t drop = ((pcm_ring.size() - max_buf_samples) / static_cast<size_t>(ch)) * static_cast<size_t>(ch);
                            if (drop > 0) {
                                pcm_ring.erase(pcm_ring.begin(), pcm_ring.begin() + static_cast<ptrdiff_t>(drop));
                            }
                        }
                    }
                }
            }

            if (sock_fd >= 0 && audio_active) {
                if (!audio_playing) {
                    if (pcm_ring.size() >= prebuf_samples) {
                        audio_playing = true;
                    }
                }
                if (audio_playing) {
                    if (pcm_ring.size() >= need_samples) {
                        memcpy(pcm.data(), pcm_ring.data(), need_samples * sizeof(int16_t));
                        pcm_ring.erase(pcm_ring.begin(), pcm_ring.begin() + static_cast<ptrdiff_t>(need_samples));
                    } else {
                        // Stream paused or brief underrun: fade out remaining samples cleanly.
                        const size_t rem_frames = pcm_ring.size() / static_cast<size_t>(ch);
                        for (size_t f = 0; f < rem_frames; ++f) {
                            float gain = 1.0f - static_cast<float>(f) / static_cast<float>(std::max<size_t>(1, rem_frames));
                            for (int c = 0; c < ch; ++c) {
                                size_t idx = f * static_cast<size_t>(ch) + static_cast<size_t>(c);
                                pcm[idx] = static_cast<int16_t>(static_cast<float>(pcm_ring[idx]) * gain);
                            }
                        }
                        pcm_ring.clear();
                        audio_playing = false;
                        ++underrun_count;
                        if (underrun_count == 1 || (underrun_count % 50) == 0) {
                            LOGD("audio tap stream paused/underrun (count=%llu)",
                                 static_cast<unsigned long long>(underrun_count));
                        }
                    }
                }
            } else if (fifo_fd >= 0) {
                size_t want_bytes = pcm.size() * sizeof(int16_t);
                uint8_t* dst = reinterpret_cast<uint8_t*>(pcm.data());
                size_t got = 0;
                while (got < want_bytes && !stop_.load()) {
                    ssize_t n = read(fifo_fd, dst + got, want_bytes - got);
                    if (n > 0) {
                        got += static_cast<size_t>(n);
                    } else if (n == 0) {
                        close(fifo_fd);
                        fifo_fd = open(audio_cfg_.fifo_path.c_str(), O_RDONLY | O_NONBLOCK);
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        close(fifo_fd);
                        fifo_fd = -1;
                        break;
                    }
                }
                if (got == 0 && audio_cfg_.tone_hz > 0) {
                    const double step = 2.0 * M_PI * audio_cfg_.tone_hz / rate;
                    for (int i = 0; i < frame_samples; ++i) {
                        int16_t s = static_cast<int16_t>(sin(phase) * 4000.0);
                        phase += step;
                        if (phase >= 2.0 * M_PI) phase -= 2.0 * M_PI;
                        for (int c = 0; c < ch; ++c) pcm[static_cast<size_t>(i) * ch + c] = s;
                    }
                }
            } else {
                if (!audio_cfg_.fifo_path.empty()) {
                    fifo_fd = open(audio_cfg_.fifo_path.c_str(), O_RDONLY | O_NONBLOCK);
                }
                if (audio_cfg_.tone_hz > 0) {
                    const double step = 2.0 * M_PI * audio_cfg_.tone_hz / rate;
                    for (int i = 0; i < frame_samples; ++i) {
                        int16_t s = static_cast<int16_t>(sin(phase) * 4000.0);
                        phase += step;
                        if (phase >= 2.0 * M_PI) phase -= 2.0 * M_PI;
                        for (int c = 0; c < ch; ++c) pcm[static_cast<size_t>(i) * ch + c] = s;
                    }
                }
            }

            if (audio_active) {
                int nbytes = opus_encode(enc, pcm.data(), frame_samples, opus_buf.data(),
                                         static_cast<opus_int32>(opus_buf.size()));
                if (nbytes > 0) {
                    std::lock_guard<std::mutex> lk(sess->audio_mutex);
                    if (sess->audio_rtp_config) {
                        if (!sess->audio_rtp_ts_init) {
                            sess->audio_rtp_timestamp = sess->audio_rtp_config->startTimestamp;
                            sess->audio_rtp_ts_init = true;
                        } else {
                            sess->audio_rtp_timestamp += rtp_step;
                        }
                        sess->audio_rtp_config->timestamp = sess->audio_rtp_timestamp;
                    }
                    if (sess->audio_sr_reporter) {
                        auto now = std::chrono::steady_clock::now();
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - sess->last_audio_sr_time).count() >= 1000) {
                            sess->audio_sr_reporter->setNeedsToReport();
                            sess->last_audio_sr_time = now;
                        }
                    }
                    try {
                        if (sess->audio_track->send(reinterpret_cast<const rtc::byte*>(opus_buf.data()),
                                                    static_cast<size_t>(nbytes))) {
                            sess->audio_frames_sent.fetch_add(1);
                            audio_frames_sent_.fetch_add(1);
                        }
                    } catch (...) {
                    }
                }
            }

            std::this_thread::sleep_until(next_tick);
        }
        if (sock_fd >= 0) close(sock_fd);
        if (fifo_fd >= 0) close(fifo_fd);
        opus_encoder_destroy(enc);
#endif
    }

    void Shutdown() {
        stop_.store(true);
        ws_hub_.CloseAll();
        gles_relay_.Stop();
        CloseLayerShm();
        if (g_agent_instance == this) g_agent_instance = nullptr;
        http_.Stop();
        {
            std::lock_guard<std::mutex> lk(session_mutex_);
            if (session_) {
                session_->closed.store(true);
                try {
                    if (session_->pc) session_->pc->close();
                } catch (...) {
                }
                session_.reset();
            }
        }
        if (shm_ptr_) {
            munmap(shm_ptr_, shm_size_);
            shm_ptr_ = nullptr;
            hdr_ = nullptr;
            yuv_ = nullptr;
        }
        if (shm_fd_ >= 0) {
            close(shm_fd_);
            shm_fd_ = -1;
        }
        if (notify_fd_ >= 0) {
            close(notify_fd_);
            notify_fd_ = -1;
        }
        if (wake_pipe_[0] >= 0) {
            close(wake_pipe_[0]);
            wake_pipe_[0] = -1;
        }
        if (wake_pipe_[1] >= 0) {
            close(wake_pipe_[1]);
            wake_pipe_[1] = -1;
        }
    }

    Config cfg_;
    AudioConfig audio_cfg_;
    UinputTouch touch_;
    cpws::GraphicsWsHub ws_hub_;
    gles::GlesRelay gles_relay_;
    std::mutex kf_mu_;
    std::vector<uint8_t> last_layer_keyframe_;

    int layer_shm_fd_ = -1;
    uint8_t* layer_shm_ptr_ = nullptr;
    size_t layer_shm_size_ = 0;
    cpcr::LayerShmControl* layer_ctrl_ = nullptr;
    std::vector<uint8_t> layer_tx_buf_;
    std::vector<uint8_t> layer_chunk_buf_;
    std::atomic<bool> layer_resync_requested_{false};
    std::atomic<uint64_t> layer_frames_total_{0};
    std::atomic<uint64_t> layer_bytes_total_{0};
    FastX264Encoder encoder_;
    HttpServer http_;

    int shm_fd_ = -1;
    void* shm_ptr_ = nullptr;
    size_t shm_size_ = 0;
    hwcfast::ShmFrameHeader* hdr_ = nullptr;
    uint8_t* yuv_ = nullptr;
    int shm_w_ = 0;
    int shm_h_ = 0;
    std::vector<uint8_t> frame_buf_;
    std::atomic<uint64_t> status_seq_{0};
    std::atomic<int> status_w_{0};
    std::atomic<int> status_h_{0};

    int notify_fd_ = -1;
    int wake_pipe_[2] = {-1, -1};

    std::mutex session_mutex_;
    std::shared_ptr<Session> session_;
    std::atomic<bool> force_idr_{false};
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> frames_encoded_{0};
    std::atomic<uint64_t> frames_sent_{0};
    std::atomic<uint64_t> audio_frames_sent_{0};

    static Agent* g_agent_instance;
};

Agent* Agent::g_agent_instance = nullptr;

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf(
                "cloudphone_agent - Redroid HWC -> x264 -> WebRTC -> uinput touch\n"
                "Environment variables:\n"
                "  CLOUDPHONE_SHM        shared memory path (default /data/local/tmp/hwc_fb.shm)\n"
                "  CLOUDPHONE_SOCK       notify socket path (default /data/local/tmp/hwc_notify.sock)\n"
                "  CLOUDPHONE_LISTEN     HTTP bind address (default 0.0.0.0)\n"
                "  CLOUDPHONE_PORT       HTTP port (default 8080)\n"
                "  CLOUDPHONE_INDEX      path to index.html served at / (default /opt/cloudphone/index.html)\n"
                "  CLOUDPHONE_STUN       STUN URL (default stun:stun.l.google.com:19302, \"none\" disables)\n"
                "  CLOUDPHONE_TURN_HOST  TURN host the agent contacts (default 127.0.0.1, \"none\" disables)\n"
                "  CLOUDPHONE_TURN_PORT  TURN port (default 3478)\n"
                "  CLOUDPHONE_TURN_USER  TURN username (default webrtcuser)\n"
                "  CLOUDPHONE_TURN_PASS  TURN password\n"
                "  CLOUDPHONE_FPS        max encode fps (default 25)\n"
                "  CLOUDPHONE_BITRATE    x264 ABR bitrate kbps (default 1400)\n"
                "  CLOUDPHONE_LOG_LEVEL  0 quiet, 1 info, 2 debug (default 1)\n");
            return 0;
        }
    }
    Config cfg = LoadConfig();
    Agent agent(std::move(cfg));
    return agent.Run();
}
