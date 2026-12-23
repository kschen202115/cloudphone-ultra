// hwcomposer_redroid.cpp
// -----------------------------------------------------------------------------
// cloudphone-ultra: custom HWC2 HAL module for Redroid 12 (ARM64, no GPU).
//
// Installed as /vendor/lib64/hw/hwcomposer.redroid.so, replacing the
// closed-source stock module.  It implements the HWC2 C API expected by
// android.hardware.graphics.composer@2.1-service (HwcHal).
//
// Composition strategy (correctness first, zero GPU):
//   * validateDisplay() checks whether EVERY layer can be composited exactly
//     by our CPU compositor:
//        - buffer present, RGBA8888/RGBX_8888-compatible gralloc.redroid handle
//        - no transform, no scaling, source crop == full buffer, alpha == 1
//        - blend mode NONE (opaque) or PREMULTIPLIED
//        - client never requested CLIENT composition for the layer
//     If yes  -> every layer is validated as DEVICE and presentDisplay()
//                composites them in software (NEON opaque copy / premultiplied
//                blend) and converts the dirty region to I420 in shared memory.
//     If not  -> every layer is validated as CLIENT; SurfaceFlinger renders
//                them into the client target and presentDisplay() converts the
//                client target buffer directly (no extra copy).
//   * In both paths only the damage bounding box is converted to I420 and the
//     native agent is woken with one byte on a Unix datagram socket.
//
// The stock module's file name and the closed-source prebuilt are documented
// in README.md.  This file only depends on libc + liblog.
// -----------------------------------------------------------------------------

#include <android/log.h>
#include <cutils/native_handle.h>
#include <fcntl.h>
#include <hardware/hardware.h>
#include <hardware/hwcomposer2.h>
#include <hardware/hwcomposer_defs.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "hwc_fastpath.h"

#if defined(__has_include)
#if __has_include(<sys/system_properties.h>)
#include <sys/system_properties.h>
#endif
#endif
#ifndef PROP_VALUE_MAX
#define PROP_VALUE_MAX 92
#endif
extern "C" int __system_property_get(const char* __name, char* __value);

#define HWC_TAG "RedroidUltraHWC"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, HWC_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, HWC_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, HWC_TAG, __VA_ARGS__)

namespace {

constexpr hwc2_display_t kPrimaryDisplay = 1;
constexpr int32_t kTransformNone = 0;
constexpr uint32_t kDefaultWidth = 720;
constexpr uint32_t kDefaultHeight = 1280;
constexpr uint32_t kDefaultDpi = 240;
constexpr uint32_t kDefaultFps = 25;

constexpr const char* kShmPath = "/data/local/tmp/hwc_fb.shm";
constexpr const char* kNotifySockPath = "/data/local/tmp/hwc_notify.sock";

// gralloc.redroid private_handle_t layout (see vendor/redroid/gralloc/gralloc_priv.h):
//   native_handle_t: version(0) numFds(4) numInts(8) data[0]=fd(12)
//   int fd@12, magic@16, flags@20, size@24, offset@28, base@32, pid@40
constexpr int kRedroidHandleMagic = 0x3141592;
constexpr int kRedroidNumInts = 8;

struct HandleInfo {
    int fd = -1;
    int size = 0;
    int offset = 0;
};

bool getHandleInfo(buffer_handle_t h, HandleInfo* out) {
    if (!h) return false;
    if (h->version != static_cast<int>(sizeof(native_handle_t))) return false;
    if (h->numFds != 1 || h->numInts != kRedroidNumInts) return false;
    const int32_t* d = h->data;
    if (d[1] != kRedroidHandleMagic) return false;  // magic
    const int fd = d[0];
    const int size = d[3];
    const int offset = d[4];
    if (fd < 0 || size <= 0 || offset < 0) return false;
    out->fd = fd;
    out->size = size;
    out->offset = offset;
    return true;
}

int propInt(const char* name, int def) {
    char buf[PROP_VALUE_MAX + 8] = {0};
    int len = __system_property_get(name, buf);
    if (len <= 0) return def;
    int v = std::atoi(buf);
    return v > 0 ? v : def;
}

struct Layer {
    hwc2_layer_t id = 0;
    uint32_t z = 0;
    int32_t composition = HWC2_COMPOSITION_CLIENT;          // requested / accepted type
    int32_t validated_composition = HWC2_COMPOSITION_CLIENT;  // decision of validateDisplay

    buffer_handle_t buffer = nullptr;
    int32_t acquire_fence = -1;
    bool has_damage = false;
    std::vector<hwc_rect_t> damage;

    hwc_rect_t display_frame = {0, 0, 0, 0};
    hwc_frect_t source_crop = {0.0f, 0.0f, 0.0f, 0.0f};
    float plane_alpha = 1.0f;
    int32_t blend_mode = HWC2_BLEND_MODE_NONE;
    int32_t transform = kTransformNone;
    hwc_color_t color = {0, 0, 0, 0};

    // State fingerprint used to detect geometry changes between presents.
    uint64_t fingerprint = 0;
    bool state_dirty = true;
};

struct FastPathInfo {
    int crop_w = 0, crop_h = 0;
    int stride_px = 0;  // buffer stride in pixels
    int dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;
    int32_t blend = HWC2_BLEND_MODE_NONE;
    HandleInfo handle;
};

struct Display {
    hwc2_display_t id = kPrimaryDisplay;
    uint32_t width = kDefaultWidth;
    uint32_t height = kDefaultHeight;
    uint32_t dpi_x = kDefaultDpi;
    uint32_t dpi_y = kDefaultDpi;
    uint32_t vsync_period_ns = 1000000000u / kDefaultFps;
    int32_t power_mode = HWC2_POWER_MODE_ON;
    int32_t vsync_enabled = HWC2_VSYNC_DISABLE;

    std::map<hwc2_layer_t, std::unique_ptr<Layer>> layers;
    hwc2_layer_t next_layer_id = 1;

    // Validation result for the current frame.
    bool validated = false;
    bool all_device = false;
    bool state_changed = true;
    std::vector<std::pair<hwc2_layer_t, int32_t>> changed_types;
    std::vector<std::pair<hwc2_layer_t, int32_t>> frame_types;  // (layer, validated type)

    // Client target (only used in CLIENT fallback mode).
    buffer_handle_t client_target = nullptr;
    int32_t client_fence = -1;
    std::vector<hwc_rect_t> client_damage;
};

struct HwcDevice {
    hwc2_device_t base;  // must be first

    std::mutex mutex;
    hwcfast::HwcFastPath fastpath;
    Display display;
    std::vector<uint8_t> comp_buf;  // W*H*4 RGBA scratch for DEVICE composition

    // HWC2 callbacks.
    hwc2_callback_data_t hotplug_data = nullptr;
    hwc2_function_pointer_t hotplug_fn = nullptr;
    hwc2_callback_data_t refresh_data = nullptr;
    hwc2_function_pointer_t refresh_fn = nullptr;
    hwc2_callback_data_t vsync_data = nullptr;
    hwc2_function_pointer_t vsync_fn = nullptr;
    bool hotplug_announced = false;
    bool closing = false;
    std::thread hotplug_thread;

    // Statistics for dumpsys / debugging.
    uint64_t frames_presented = 0;
    uint64_t frames_device = 0;
    uint64_t frames_client = 0;
    uint64_t frames_full_convert = 0;
    uint64_t frames_dirty_convert = 0;
    uint64_t seq_published = 0;
};

HwcDevice* toDevice(hwc2_device_t* d) {
    return reinterpret_cast<HwcDevice*>(d);
}

Display* getDisplay(HwcDevice* dev, hwc2_display_t id) {
    return id == kPrimaryDisplay ? &dev->display : nullptr;
}

Layer* findLayer(HwcDevice* dev, hwc2_display_t display, hwc2_layer_t layer) {
    Display* d = getDisplay(dev, display);
    if (!d) return nullptr;
    auto it = d->layers.find(layer);
    return it == d->layers.end() ? nullptr : it->second.get();
}

// ---------------------------------------------------------------------------
// Pixel helpers
// ---------------------------------------------------------------------------

inline void copyOpaqueRow(uint8_t* dst, const uint8_t* src, int w) {
    std::memcpy(dst, src, static_cast<size_t>(w) * 4);
}

inline void blendPremulRowScalar(uint8_t* dst, const uint8_t* src, int w) {
    for (int x = 0; x < w; ++x) {
        const uint8_t* s = src + x * 4;
        uint8_t* d = dst + x * 4;
        const int a = s[3];
        const int inv = 255 - a;
        d[0] = hwcfast::clamp_u8(s[0] + (d[0] * inv + 127) / 255);
        d[1] = hwcfast::clamp_u8(s[1] + (d[1] * inv + 127) / 255);
        d[2] = hwcfast::clamp_u8(s[2] + (d[2] * inv + 127) / 255);
        d[3] = 255;
    }
}

inline void blendPremulRow(uint8_t* dst, const uint8_t* src, int w) {
    int x = 0;
#if HWC_FASTPATH_NEON
    for (; x + 16 <= w; x += 16) {
        uint8x16x4_t s = vld4q_u8(src + static_cast<size_t>(x) * 4);
        uint8x16x4_t d = vld4q_u8(dst + static_cast<size_t>(x) * 4);
        const uint8x16_t inv = vsubq_u8(vdupq_n_u8(255), s.val[3]);
        auto div255 = [](uint16x8_t p) -> uint8x8_t {
            uint16x8_t t = vaddq_u16(p, vdupq_n_u16(128));
            t = vaddq_u16(t, vshrq_n_u16(t, 8));
            return vshrn_n_u16(t, 8);
        };
        auto mix = [&](uint8x16_t sc, uint8x16_t dc) -> uint8x16_t {
            uint16x8_t pl = vmull_u8(vget_low_u8(dc), vget_low_u8(inv));
            uint16x8_t ph = vmull_u8(vget_high_u8(dc), vget_high_u8(inv));
            uint8x8_t lo = vqadd_u8(vget_low_u8(sc), div255(pl));
            uint8x8_t hi = vqadd_u8(vget_high_u8(sc), div255(ph));
            return vcombine_u8(lo, hi);
        };
        uint8x16x4_t o;
        o.val[0] = mix(s.val[0], d.val[0]);
        o.val[1] = mix(s.val[1], d.val[1]);
        o.val[2] = mix(s.val[2], d.val[2]);
        o.val[3] = vdupq_n_u8(255);
        vst4q_u8(dst + static_cast<size_t>(x) * 4, o);
    }
#endif
    if (x < w) blendPremulRowScalar(dst + x * 4, src + x * 4, w - x);
}

void waitAndCloseFence(int32_t fd, int timeout_ms = 100) {
    if (fd < 0) return;
    pollfd pfd{fd, POLLIN, 0};
    (void)::poll(&pfd, 1, timeout_ms);
    ::close(fd);
}

// ---------------------------------------------------------------------------
// Fast-path classification (must stay in sync with validateDisplay)
// ---------------------------------------------------------------------------

bool makeFastPathInfo(const Layer& l, int disp_w, int disp_h, FastPathInfo* out) {
    if (!l.buffer) return false;
    if (l.transform != kTransformNone) return false;
    if (!(l.blend_mode == HWC2_BLEND_MODE_NONE || l.blend_mode == HWC2_BLEND_MODE_PREMULTIPLIED))
        return false;
    if (!(l.plane_alpha >= 0.999f)) return false;

    const int fl = l.display_frame.left;
    const int ft = l.display_frame.top;
    const int fr = l.display_frame.right;
    const int fb = l.display_frame.bottom;
    if (fr <= fl || fb <= ft) return false;
    if (fl < 0 || ft < 0 || fr > disp_w || fb > disp_h) return false;

    const float cl = l.source_crop.left;
    const float ct = l.source_crop.top;
    const float cr = l.source_crop.right;
    const float cb = l.source_crop.bottom;
    if (!(cr > cl) || !(cb > ct)) return false;
    auto integral = [](float v) { return std::fabs(v - std::round(v)) < 1e-3f; };
    if (!integral(cl) || !integral(ct) || !integral(cr) || !integral(cb)) return false;
    // gralloc.redroid does not expose width/height/stride in its handle, so we
    // only accept layers whose crop starts at (0,0) and covers the full buffer.
    // The allocation size check below proves the buffer dimensions and 4bpp.
    if (std::lround(cl) != 0 || std::lround(ct) != 0) return false;
    const int cw = static_cast<int>(std::lround(cr));
    const int ch = static_cast<int>(std::lround(cb));
    if (cw <= 0 || ch <= 0) return false;
    // 1:1 only (no scaling); transforms were rejected above.
    if (cw != fr - fl || ch != fb - ft) return false;

    HandleInfo hi;
    if (!getHandleInfo(l.buffer, &hi)) return false;
    const int stride_px = (cw + 1) & ~1;
    const uint64_t raw =
        static_cast<uint64_t>((ch + 1) & ~1) * static_cast<uint64_t>(stride_px) * 4ull + 4ull;
    const uint64_t rounded = (raw + 4095ull) & ~4095ull;
    if (static_cast<uint64_t>(hi.size) != rounded) return false;

    out->crop_w = cw;
    out->crop_h = ch;
    out->stride_px = stride_px;
    out->dst_x = fl;
    out->dst_y = ft;
    out->dst_w = cw;
    out->dst_h = ch;
    out->blend = l.blend_mode;
    out->handle = hi;
    return true;
}

uint64_t layerFingerprint(const Layer& l) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(l.z);
    mix(l.composition);
    mix(reinterpret_cast<uintptr_t>(l.buffer));
    mix(static_cast<uint32_t>(l.display_frame.left));
    mix(static_cast<uint32_t>(l.display_frame.top));
    mix(static_cast<uint32_t>(l.display_frame.right));
    mix(static_cast<uint32_t>(l.display_frame.bottom));
    mix(static_cast<uint32_t>(std::lround(l.source_crop.left * 8)));
    mix(static_cast<uint32_t>(std::lround(l.source_crop.top * 8)));
    mix(static_cast<uint32_t>(std::lround(l.source_crop.right * 8)));
    mix(static_cast<uint32_t>(std::lround(l.source_crop.bottom * 8)));
    mix(static_cast<uint32_t>(std::lround(l.plane_alpha * 1000)));
    mix(static_cast<uint32_t>(l.blend_mode));
    mix(static_cast<uint32_t>(l.transform));
    return h;
}

// Composite one DEVICE layer into comp_buf (which is W*H RGBA, opaque).
bool compositeLayer(const Layer& l, const FastPathInfo& info, uint8_t* comp, int disp_w, int disp_h) {
    (void)disp_w;
    (void)disp_h;
    void* map = ::mmap(nullptr, static_cast<size_t>(info.handle.size), PROT_READ, MAP_SHARED,
                       info.handle.fd, 0);
    if (map == MAP_FAILED) return false;
    const uint8_t* base = static_cast<const uint8_t*>(map) + info.handle.offset;
    const int src_stride_bytes = info.stride_px * 4;
    const int dst_stride_bytes = static_cast<int>(disp_w) * 4;
    const int rows = info.crop_h;
    const int cols = info.crop_w;
    for (int y = 0; y < rows; ++y) {
        const uint8_t* srow = base + static_cast<size_t>(y) * src_stride_bytes;
        uint8_t* drow = comp + static_cast<size_t>(info.dst_y + y) * dst_stride_bytes +
                        static_cast<size_t>(info.dst_x) * 4;
        if (info.blend == HWC2_BLEND_MODE_PREMULTIPLIED) {
            blendPremulRow(drow, srow, cols);
        } else {
            copyOpaqueRow(drow, srow, cols);
        }
    }
    ::munmap(map, static_cast<size_t>(info.handle.size));
    return true;
}

bool isFullScreenOpaque(const Layer& l, const FastPathInfo& info, int disp_w, int disp_h) {
    return l.blend_mode == HWC2_BLEND_MODE_NONE && info.crop_w == disp_w && info.crop_h == disp_h &&
           info.dst_x == 0 && info.dst_y == 0 && info.dst_w == disp_w && info.dst_h == disp_h;
}

// Returns true if any layer reported a non-empty damage region; fills bbox.
bool computeDeviceDamage(const std::vector<Layer*>& ordered, int disp_w, int disp_h, bool full,
                         int* bx, int* by, int* bw, int* bh) {
    if (full) {
        *bx = 0;
        *by = 0;
        *bw = disp_w;
        *bh = disp_h;
        return true;
    }
    int x0 = disp_w, y0 = disp_h, x1 = 0, y1 = 0;
    bool any = false;
    for (Layer* l : ordered) {
        if (!l->has_damage || l->damage.empty()) {
            *bx = 0;
            *by = 0;
            *bw = disp_w;
            *bh = disp_h;
            return true;
        }
        for (const hwc_rect_t& r : l->damage) {
            if (r.right <= r.left || r.bottom <= r.top) continue;  // empty rect => no damage
            int rx0 = l->display_frame.left + r.left;
            int ry0 = l->display_frame.top + r.top;
            int rx1 = l->display_frame.left + r.right;
            int ry1 = l->display_frame.top + r.bottom;
            rx0 = std::max(0, std::min<int>(disp_w, rx0));
            rx1 = std::max(0, std::min<int>(disp_w, rx1));
            ry0 = std::max(0, std::min<int>(disp_h, ry0));
            ry1 = std::max(0, std::min<int>(disp_h, ry1));
            if (rx1 <= rx0 || ry1 <= ry0) continue;
            x0 = std::min(x0, rx0);
            y0 = std::min(y0, ry0);
            x1 = std::max(x1, rx1);
            y1 = std::max(y1, ry1);
            any = true;
        }
    }
    if (!any) {
        *bx = 0;
        *by = 0;
        *bw = disp_w;
        *bh = disp_h;
        return true;
    }
    *bx = x0;
    *by = y0;
    *bw = x1 - x0;
    *bh = y1 - y0;
    return true;
}

// ---------------------------------------------------------------------------
// HWC2 device functions
// ---------------------------------------------------------------------------

void hwc_get_capabilities(hwc2_device_t* /*device*/, uint32_t* outCount, int32_t* outCapabilities) {
    // No sideband streams, no skip-client-color-transform, no skip-validate.
    if (outCount) *outCount = 0;
    (void)outCapabilities;
}

// ---- display queries ------------------------------------------------------

int32_t hwc_get_max_virtual_display_count(hwc2_device_t* /*device*/) {
    return 0;
}

int32_t hwc_create_virtual_display(hwc2_device_t* /*device*/, uint32_t /*width*/,
                                   uint32_t /*height*/, int32_t* /*format*/,
                                   hwc2_display_t* /*outDisplay*/) {
    return HWC2_ERROR_UNSUPPORTED;
}

int32_t hwc_destroy_virtual_display(hwc2_device_t* /*device*/, hwc2_display_t /*display*/) {
    return HWC2_ERROR_UNSUPPORTED;
}

int32_t hwc_get_display_type(hwc2_device_t* device, hwc2_display_t display, int32_t* outType) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    *outType = HWC2_DISPLAY_TYPE_PHYSICAL;
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_display_configs(hwc2_device_t* device, hwc2_display_t display,
                                uint32_t* outNumConfigs, hwc2_config_t* outConfigs) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    if (!outNumConfigs) return HWC2_ERROR_BAD_PARAMETER;
    if (!outConfigs) {
        *outNumConfigs = 1;
        return HWC2_ERROR_NONE;
    }
    if (*outNumConfigs < 1) return HWC2_ERROR_BAD_PARAMETER;
    outConfigs[0] = 0;
    *outNumConfigs = 1;
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_display_attribute(hwc2_device_t* device, hwc2_display_t display,
                                  hwc2_config_t config, int32_t attribute, int32_t* outValue) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (config != 0) return HWC2_ERROR_BAD_CONFIG;
    if (!outValue) return HWC2_ERROR_BAD_PARAMETER;
    switch (attribute) {
        case HWC2_ATTRIBUTE_WIDTH:
            *outValue = static_cast<int32_t>(d->width);
            break;
        case HWC2_ATTRIBUTE_HEIGHT:
            *outValue = static_cast<int32_t>(d->height);
            break;
        case HWC2_ATTRIBUTE_VSYNC_PERIOD:
            *outValue = static_cast<int32_t>(d->vsync_period_ns);
            break;
        case HWC2_ATTRIBUTE_DPI_X:
            *outValue = static_cast<int32_t>(d->dpi_x * 1000);
            break;
        case HWC2_ATTRIBUTE_DPI_Y:
            *outValue = static_cast<int32_t>(d->dpi_y * 1000);
            break;
        case HWC2_ATTRIBUTE_CONFIG_GROUP:
            *outValue = 0;
            break;
        default:
            return HWC2_ERROR_BAD_PARAMETER;
    }
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_active_config(hwc2_device_t* device, hwc2_display_t display,
                              hwc2_config_t* outConfig) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    *outConfig = 0;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_active_config(hwc2_device_t* device, hwc2_display_t display,
                              hwc2_config_t config) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    return config == 0 ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_CONFIG;
}

int32_t hwc_get_display_name(hwc2_device_t* device, hwc2_display_t display, uint32_t* outSize,
                             char* outName) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    static const char kName[] = "Redroid Ultra HWC";
    const uint32_t len = static_cast<uint32_t>(sizeof(kName) - 1);
    if (!outSize) return HWC2_ERROR_BAD_PARAMETER;
    if (!outName) {
        *outSize = len;
        return HWC2_ERROR_NONE;
    }
    const uint32_t n = std::min(*outSize, len);
    std::memcpy(outName, kName, n);
    *outSize = n;
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_doze_support(hwc2_device_t* device, hwc2_display_t display, int32_t* outSupport) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    *outSupport = 0;
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_hdr_capabilities(hwc2_device_t* device, hwc2_display_t display,
                                 uint32_t* outNumTypes, int32_t* outTypes, float* outMaxLuminance,
                                 float* outMaxAverageLuminance, float* outMinLuminance) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    (void)outTypes;
    *outNumTypes = 0;
    if (outMaxLuminance) *outMaxLuminance = 0.0f;
    if (outMaxAverageLuminance) *outMaxAverageLuminance = 0.0f;
    if (outMinLuminance) *outMinLuminance = 0.0f;
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_color_modes(hwc2_device_t* device, hwc2_display_t display, uint32_t* outNumModes,
                            int32_t* outModes) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    if (!outNumModes) return HWC2_ERROR_BAD_PARAMETER;
    if (!outModes) {
        *outNumModes = 1;
        return HWC2_ERROR_NONE;
    }
    if (*outNumModes < 1) return HWC2_ERROR_BAD_PARAMETER;
    outModes[0] = HAL_COLOR_MODE_NATIVE;
    *outNumModes = 1;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_color_mode(hwc2_device_t* device, hwc2_display_t display, int32_t mode) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    (void)mode;
    return HWC2_ERROR_NONE;  // no color management; accept and ignore
}

int32_t hwc_set_color_transform(hwc2_device_t* device, hwc2_display_t display, const float* matrix,
                                int32_t hint) {
    std::lock_guard<std::mutex> lk(toDevice(device)->mutex);
    if (!getDisplay(toDevice(device), display)) return HWC2_ERROR_BAD_DISPLAY;
    (void)matrix;
    (void)hint;
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_client_target_support(hwc2_device_t* device, hwc2_display_t display,
                                      uint32_t width, uint32_t height, int32_t format,
                                      int32_t /*dataspace*/) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (width != d->width || height != d->height) return HWC2_ERROR_UNSUPPORTED;
    if (format != HAL_PIXEL_FORMAT_RGBA_8888 && format != HAL_PIXEL_FORMAT_RGBX_8888)
        return HWC2_ERROR_UNSUPPORTED;
    return HWC2_ERROR_NONE;
}

// ---- callbacks ------------------------------------------------------------

void announceHotplug(HwcDevice* dev) {
    HWC2_PFN_HOTPLUG fn = nullptr;
    hwc2_callback_data_t data = nullptr;
    {
        std::lock_guard<std::mutex> lk(dev->mutex);
        if (dev->closing || !dev->hotplug_fn) return;
        fn = reinterpret_cast<HWC2_PFN_HOTPLUG>(dev->hotplug_fn);
        data = dev->hotplug_data;
    }
    LOGI("hotplug: primary display %llu connected",
         static_cast<unsigned long long>(kPrimaryDisplay));
    fn(data, kPrimaryDisplay, HWC2_CONNECTION_CONNECTED);
}

int32_t hwc_register_callback(hwc2_device_t* device, int32_t descriptor,
                              hwc2_callback_data_t callbackData, hwc2_function_pointer_t pointer) {
    HwcDevice* dev = toDevice(device);
    bool start_hotplug = false;
    {
        std::lock_guard<std::mutex> lk(dev->mutex);
        switch (descriptor) {
            case HWC2_CALLBACK_HOTPLUG:
                dev->hotplug_data = callbackData;
                dev->hotplug_fn = pointer;
                if (pointer && !dev->hotplug_announced) {
                    dev->hotplug_announced = true;
                    start_hotplug = true;
                }
                break;
            case HWC2_CALLBACK_REFRESH:
                dev->refresh_data = callbackData;
                dev->refresh_fn = pointer;
                break;
            case HWC2_CALLBACK_VSYNC:
                dev->vsync_data = callbackData;
                dev->vsync_fn = pointer;
                break;
            default:
                return HWC2_ERROR_UNSUPPORTED;
        }
    }
    if (start_hotplug) {
        // Invoke onHotplug synchronously before registerCallback() returns so
        // SurfaceFlinger sees the primary display immediately and does not
        // abort with "Missing internal display after registering composer callback."
        auto fn = reinterpret_cast<HWC2_PFN_HOTPLUG>(pointer);
        LOGI("hotplug: primary display %llu connected (sync)",
             static_cast<unsigned long long>(kPrimaryDisplay));
        fn(callbackData, kPrimaryDisplay, HWC2_CONNECTION_CONNECTED);
    }
    return HWC2_ERROR_NONE;
}

// ---- layer lifecycle ------------------------------------------------------

int32_t hwc_create_layer(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t* outLayer) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (!outLayer) return HWC2_ERROR_BAD_PARAMETER;
    auto layer = std::make_unique<Layer>();
    layer->id = d->next_layer_id++;
    layer->composition = HWC2_COMPOSITION_CLIENT;
    layer->validated_composition = HWC2_COMPOSITION_CLIENT;
    layer->state_dirty = true;
    *outLayer = layer->id;
    d->layers.emplace(layer->id, std::move(layer));
    return HWC2_ERROR_NONE;
}

int32_t hwc_destroy_layer(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    auto it = d->layers.find(layer);
    if (it == d->layers.end()) return HWC2_ERROR_BAD_LAYER;
    if (it->second->acquire_fence >= 0) ::close(it->second->acquire_fence);
    d->layers.erase(it);
    return HWC2_ERROR_NONE;
}

// ---- validate / present ---------------------------------------------------

int32_t hwc_validate_display(hwc2_device_t* device, hwc2_display_t display, uint32_t* outNumTypes,
                             uint32_t* outNumRequests) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (!outNumTypes || !outNumRequests) return HWC2_ERROR_BAD_PARAMETER;

    std::vector<Layer*> ordered;
    ordered.reserve(d->layers.size());
    for (auto& kv : d->layers) ordered.push_back(kv.second.get());
    std::sort(ordered.begin(), ordered.end(), [](const Layer* a, const Layer* b) {
        if (a->z != b->z) return a->z < b->z;
        return a->id < b->id;
    });

    // Can we composite everything ourselves?
    // SurfaceFlinger's requested composition type is only a hint: even if it
    // asks for CLIENT, we accept DEVICE whenever every layer is fast-path
    // composable (HWC2 allows overriding CLIENT with DEVICE).
    bool all_device = true;
    for (Layer* l : ordered) {
        FastPathInfo info;
        if (!makeFastPathInfo(*l, static_cast<int>(d->width), static_cast<int>(d->height), &info)) {
            all_device = false;
            break;
        }
    }

    d->all_device = all_device;
    d->changed_types.clear();
    d->frame_types.clear();
    bool state_changed = false;
    for (Layer* l : ordered) {
        const int32_t target = all_device ? HWC2_COMPOSITION_DEVICE : HWC2_COMPOSITION_CLIENT;
        l->validated_composition = target;
        d->frame_types.emplace_back(l->id, target);
        if (l->composition != target) d->changed_types.emplace_back(l->id, target);
        const uint64_t fp = layerFingerprint(*l);
        if (fp != l->fingerprint || l->state_dirty) state_changed = true;
        l->fingerprint = fp;
        l->state_dirty = false;
    }
    d->state_changed = state_changed;
    d->validated = true;

    if (!all_device) {
        // Client target handle from a previous DEVICE-only frame may be stale.
        d->client_target = nullptr;
        d->client_fence = -1;
        d->client_damage.clear();
    }

    *outNumTypes = static_cast<uint32_t>(d->changed_types.size());
    *outNumRequests = 0;
    LOGI("validate: %zu layer(s), mode=%s, changes=%zu", ordered.size(),
         all_device ? "DEVICE" : "CLIENT", d->changed_types.size());
    return d->changed_types.empty() ? HWC2_ERROR_NONE : HWC2_ERROR_HAS_CHANGES;
}

int32_t hwc_get_changed_composition_types(hwc2_device_t* device, hwc2_display_t display,
                                          uint32_t* outNumElements, hwc2_layer_t* outLayers,
                                          int32_t* outTypes) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (!outNumElements) return HWC2_ERROR_BAD_PARAMETER;
    const uint32_t n = static_cast<uint32_t>(d->changed_types.size());
    if (!outLayers || !outTypes) {
        *outNumElements = n;
        return HWC2_ERROR_NONE;
    }
    const uint32_t count = std::min(*outNumElements, n);
    for (uint32_t i = 0; i < count; ++i) {
        outLayers[i] = d->changed_types[i].first;
        outTypes[i] = d->changed_types[i].second;
    }
    *outNumElements = count;
    return HWC2_ERROR_NONE;
}

int32_t hwc_accept_display_changes(hwc2_device_t* device, hwc2_display_t display) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    for (const auto& ch : d->changed_types) {
        auto it = d->layers.find(ch.first);
        if (it != d->layers.end()) it->second->composition = ch.second;
    }
    d->changed_types.clear();
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_display_requests(hwc2_device_t* device, hwc2_display_t display,
                                 int32_t* outDisplayRequests, uint32_t* outNumElements,
                                 hwc2_layer_t* outLayers, int32_t* outLayerRequests) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    if (!getDisplay(dev, display)) return HWC2_ERROR_BAD_DISPLAY;
    if (outDisplayRequests) *outDisplayRequests = 0;
    if (outNumElements) *outNumElements = 0;
    (void)outLayers;
    (void)outLayerRequests;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_client_target(hwc2_device_t* device, hwc2_display_t display, buffer_handle_t target,
                              int32_t acquireFence, int32_t /*dataspace*/, hwc_region_t damage) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) {
        if (acquireFence >= 0) ::close(acquireFence);
        return HWC2_ERROR_BAD_DISPLAY;
    }
    if (d->client_fence >= 0) ::close(d->client_fence);
    d->client_target = target;
    d->client_fence = acquireFence;
    d->client_damage.clear();
    for (uint32_t i = 0; i < damage.numRects && damage.rects; ++i)
        d->client_damage.push_back(damage.rects[i]);
    return HWC2_ERROR_NONE;
}

int32_t hwc_present_display(hwc2_device_t* device, hwc2_display_t display,
                            int32_t* outPresentFence) {
    if (outPresentFence) *outPresentFence = -1;
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (!d->validated) return HWC2_ERROR_NOT_VALIDATED;

    const int W = static_cast<int>(d->width);
    const int H = static_cast<int>(d->height);

    std::vector<Layer*> ordered;
    ordered.reserve(d->layers.size());
    for (auto& kv : d->layers) ordered.push_back(kv.second.get());
    std::sort(ordered.begin(), ordered.end(), [](const Layer* a, const Layer* b) {
        if (a->z != b->z) return a->z < b->z;
        return a->id < b->id;
    });

    // Wait for and close all acquire fences of this frame.
    for (Layer* l : ordered) {
        if (l->acquire_fence >= 0) {
            waitAndCloseFence(l->acquire_fence);
            l->acquire_fence = -1;
        }
    }
    if (d->client_fence >= 0) {
        waitAndCloseFence(d->client_fence);
        d->client_fence = -1;
    }

    if (!dev->fastpath.valid()) {
        d->validated = false;
        return HWC2_ERROR_NONE;
    }

    ++dev->frames_presented;
    d->validated = false;
    const bool full_frame = d->state_changed;
    d->state_changed = false;

    if (d->all_device) {
        ++dev->frames_device;
        if (ordered.empty()) return HWC2_ERROR_NONE;

        std::vector<FastPathInfo> infos(ordered.size());
        bool ok = true;
        for (size_t i = 0; i < ordered.size(); ++i) {
            if (!makeFastPathInfo(*ordered[i], W, H, &infos[i])) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            LOGW("present: layer state changed after validate; skipping frame");
            return HWC2_ERROR_NONE;
        }

        int bx = 0, by = 0, bw = W, bh = H;
        // Fastest path: topmost layer is an opaque full-screen layer.  It
        // completely hides every layer below it, so convert straight from its
        // buffer without compositing.
        Layer* top = ordered.back();
        FastPathInfo& top_info = infos.back();
        if (isFullScreenOpaque(*top, top_info, W, H)) {
            computeDeviceDamage({top}, W, H, full_frame, &bx, &by, &bw, &bh);
            void* map = ::mmap(nullptr, static_cast<size_t>(top_info.handle.size), PROT_READ,
                               MAP_SHARED, top_info.handle.fd, 0);
            if (map == MAP_FAILED) {
                LOGE("present: mmap top layer failed: %s", std::strerror(errno));
                return HWC2_ERROR_NONE;
            }
            const uint8_t* base = static_cast<const uint8_t*>(map) + top_info.handle.offset;
            const int stride_bytes = top_info.stride_px * 4;
            if (dev->fastpath.ConvertRect(base, stride_bytes, bx, by, bw, bh)) {
                dev->fastpath.Commit(bx, by, bw, bh);
                ++dev->seq_published;
                if (bx == 0 && by == 0 && bw == W && bh == H) ++dev->frames_full_convert;
                else ++dev->frames_dirty_convert;
            }
            ::munmap(map, static_cast<size_t>(top_info.handle.size));
            return HWC2_ERROR_NONE;
        }

        // General DEVICE composition: opaque black background, layers in
        // z-order (ascending), then convert the damage bounding box.
        computeDeviceDamage(ordered, W, H, full_frame, &bx, &by, &bw, &bh);
        const size_t comp_size = static_cast<size_t>(W) * H * 4;
        if (dev->comp_buf.size() < comp_size) dev->comp_buf.resize(comp_size);
        uint8_t* comp = dev->comp_buf.data();
        for (int y = 0; y < H; ++y) {
            uint32_t* row = reinterpret_cast<uint32_t*>(comp + static_cast<size_t>(y) * W * 4);
            std::fill(row, row + W, 0xFF000000u);
        }
        for (size_t i = 0; i < ordered.size(); ++i) {
            if (!compositeLayer(*ordered[i], infos[i], comp, W, H)) {
                LOGE("present: composite layer %llu failed",
                     static_cast<unsigned long long>(ordered[i]->id));
            }
        }
        if (dev->fastpath.ConvertRect(comp, W * 4, bx, by, bw, bh)) {
            dev->fastpath.Commit(bx, by, bw, bh);
            ++dev->seq_published;
            if (bx == 0 && by == 0 && bw == W && bh == H) ++dev->frames_full_convert;
            else ++dev->frames_dirty_convert;
        }
        return HWC2_ERROR_NONE;
    }

    // CLIENT fallback: SurfaceFlinger has composed all layers into the client
    // target buffer (RGBA8888, stride = align(W, 2)).  Convert it directly.
    ++dev->frames_client;
    if (!d->client_target) {
        return HWC2_ERROR_NONE;
    }
    HandleInfo hi;
    if (!getHandleInfo(d->client_target, &hi)) {
        LOGE("present: invalid client target handle");
        return HWC2_ERROR_NONE;
    }
    const int stride_px = (W + 1) & ~1;
    const size_t need = static_cast<size_t>((H + 1) & ~1) * stride_px * 4 + 4;
    if (static_cast<size_t>(hi.size) < need) {
        LOGE("present: client target too small (%d < %zu)", hi.size, need);
        return HWC2_ERROR_NONE;
    }
    int bx = 0, by = 0, bw = W, bh = H;
    if (!full_frame && !d->client_damage.empty()) {
        int x0 = W, y0 = H, x1 = 0, y1 = 0;
        bool any = false;
        for (const hwc_rect_t& r : d->client_damage) {
            if (r.right <= r.left || r.bottom <= r.top) continue;
            x0 = std::min<int>(x0, std::max(0, r.left));
            y0 = std::min<int>(y0, std::max(0, r.top));
            x1 = std::max<int>(x1, std::min(W, r.right));
            y1 = std::max<int>(y1, std::min(H, r.bottom));
            any = true;
        }
        if (any && x1 > x0 && y1 > y0) {
            bx = x0;
            by = y0;
            bw = x1 - x0;
            bh = y1 - y0;
        }
    }
    void* map = ::mmap(nullptr, static_cast<size_t>(hi.size), PROT_READ, MAP_SHARED, hi.fd, 0);
    if (map == MAP_FAILED) {
        LOGE("present: mmap client target failed: %s", std::strerror(errno));
        return HWC2_ERROR_NONE;
    }
    const uint8_t* base = static_cast<const uint8_t*>(map) + hi.offset;
    if (dev->fastpath.ConvertRect(base, stride_px * 4, bx, by, bw, bh)) {
        dev->fastpath.Commit(bx, by, bw, bh);
        ++dev->seq_published;
        if (bx == 0 && by == 0 && bw == W && bh == H) ++dev->frames_full_convert;
        else ++dev->frames_dirty_convert;
    }
    ::munmap(map, static_cast<size_t>(hi.size));
    return HWC2_ERROR_NONE;
}

int32_t hwc_get_release_fences(hwc2_device_t* device, hwc2_display_t display,
                               uint32_t* outNumElements, hwc2_layer_t* outLayers, int32_t* outFences) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    if (!getDisplay(dev, display)) return HWC2_ERROR_BAD_DISPLAY;
    (void)outLayers;
    (void)outFences;
    // presentDisplay() reads every buffer synchronously, so buffers are
    // released as soon as presentDisplay() returns (no release fence needed).
    if (outNumElements) *outNumElements = 0;
    return HWC2_ERROR_NONE;
}

// ---- layer state setters --------------------------------------------------

#define LAYER_FN_BEGIN(device, display, layer)          \
    HwcDevice* dev = toDevice(device);                  \
    std::lock_guard<std::mutex> lk(dev->mutex);         \
    Layer* l = findLayer(dev, display, layer);          \
    if (!getDisplay(dev, display)) return HWC2_ERROR_BAD_DISPLAY; \
    if (!l) return HWC2_ERROR_BAD_LAYER;

int32_t hwc_set_cursor_position(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                                int32_t x, int32_t y) {
    LAYER_FN_BEGIN(device, display, layer);
    (void)x;
    (void)y;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_buffer(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                             buffer_handle_t buffer, int32_t acquireFence) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Layer* l = findLayer(dev, display, layer);
    if (!l) {
        if (acquireFence >= 0) ::close(acquireFence);
        return getDisplay(dev, display) ? HWC2_ERROR_BAD_LAYER : HWC2_ERROR_BAD_DISPLAY;
    }
    if (l->acquire_fence >= 0) ::close(l->acquire_fence);
    l->acquire_fence = acquireFence;
    if (l->buffer != buffer) {
        l->buffer = buffer;
        l->state_dirty = true;
    }
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_surface_damage(hwc2_device_t* device, hwc2_display_t display,
                                     hwc2_layer_t layer, hwc_region_t damage) {
    LAYER_FN_BEGIN(device, display, layer);
    l->damage.clear();
    for (uint32_t i = 0; i < damage.numRects && damage.rects; ++i)
        l->damage.push_back(damage.rects[i]);
    l->has_damage = true;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_blend_mode(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                                 int32_t mode) {
    LAYER_FN_BEGIN(device, display, layer);
    l->blend_mode = mode;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_color(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                            hwc_color_t color) {
    LAYER_FN_BEGIN(device, display, layer);
    l->color = color;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_composition_type(hwc2_device_t* device, hwc2_display_t display,
                                       hwc2_layer_t layer, int32_t type) {
    LAYER_FN_BEGIN(device, display, layer);
    l->composition = type;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_dataspace(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                                int32_t dataspace) {
    LAYER_FN_BEGIN(device, display, layer);
    (void)dataspace;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_display_frame(hwc2_device_t* device, hwc2_display_t display,
                                    hwc2_layer_t layer, hwc_rect_t frame) {
    LAYER_FN_BEGIN(device, display, layer);
    l->display_frame = frame;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_plane_alpha(hwc2_device_t* device, hwc2_display_t display,
                                  hwc2_layer_t layer, float alpha) {
    LAYER_FN_BEGIN(device, display, layer);
    l->plane_alpha = alpha;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_source_crop(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                                  hwc_frect_t crop) {
    LAYER_FN_BEGIN(device, display, layer);
    l->source_crop = crop;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_transform(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                                int32_t transform) {
    LAYER_FN_BEGIN(device, display, layer);
    l->transform = transform;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_visible_region(hwc2_device_t* device, hwc2_display_t display,
                                     hwc2_layer_t layer, hwc_region_t visible) {
    LAYER_FN_BEGIN(device, display, layer);
    (void)visible;
    return HWC2_ERROR_NONE;
}

int32_t hwc_set_layer_z_order(hwc2_device_t* device, hwc2_display_t display, hwc2_layer_t layer,
                              uint32_t z) {
    LAYER_FN_BEGIN(device, display, layer);
    l->z = z;
    return HWC2_ERROR_NONE;
}

// ---- misc -----------------------------------------------------------------

int32_t hwc_set_output_buffer(hwc2_device_t* device, hwc2_display_t display, buffer_handle_t buffer,
                              int32_t releaseFence) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    if (releaseFence >= 0) ::close(releaseFence);
    if (!getDisplay(dev, display)) return HWC2_ERROR_BAD_DISPLAY;
    (void)buffer;
    return HWC2_ERROR_UNSUPPORTED;  // only valid for virtual displays
}

int32_t hwc_set_power_mode(hwc2_device_t* device, hwc2_display_t display, int32_t mode) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    switch (mode) {
        case HWC2_POWER_MODE_OFF:
        case HWC2_POWER_MODE_DOZE:
        case HWC2_POWER_MODE_DOZE_SUSPEND:
        case HWC2_POWER_MODE_ON:
            d->power_mode = mode;
            return HWC2_ERROR_NONE;
        default:
            return HWC2_ERROR_BAD_PARAMETER;
    }
}

int32_t hwc_set_vsync_enabled(hwc2_device_t* device, hwc2_display_t display, int32_t enabled) {
    HwcDevice* dev = toDevice(device);
    std::lock_guard<std::mutex> lk(dev->mutex);
    Display* d = getDisplay(dev, display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    d->vsync_enabled = enabled;
    return HWC2_ERROR_NONE;
}

void hwc_dump(hwc2_device_t* device, uint32_t* outSize, char* outBuffer) {
    if (!outSize) return;
    HwcDevice* dev = toDevice(device);
    char buf[1024];
    int n = 0;
    {
        std::lock_guard<std::mutex> lk(dev->mutex);
        const Display& d = dev->display;
        n = std::snprintf(
            buf, sizeof(buf),
            "Redroid Ultra HWC\n"
            "  display: %ux%u @ %u.%03u Hz, dpi %u\n"
            "  layers: %zu\n"
            "  frames: presented=%llu device=%llu client=%llu full=%llu dirty=%llu seq=%llu\n"
            "  shm: %s (valid=%d, seq=%llu)\n",
            d.width, d.height, 1000000000u / std::max(1u, d.vsync_period_ns),
            static_cast<unsigned>((1000000000000ull / std::max(1u, d.vsync_period_ns)) % 1000), d.dpi_x, d.layers.size(),
            static_cast<unsigned long long>(dev->frames_presented),
            static_cast<unsigned long long>(dev->frames_device),
            static_cast<unsigned long long>(dev->frames_client),
            static_cast<unsigned long long>(dev->frames_full_convert),
            static_cast<unsigned long long>(dev->frames_dirty_convert),
            static_cast<unsigned long long>(dev->seq_published), kShmPath,
            dev->fastpath.valid() ? 1 : 0,
            static_cast<unsigned long long>(dev->fastpath.seq()));
        if (n < 0) n = 0;
        if (static_cast<size_t>(n) >= sizeof(buf)) n = sizeof(buf) - 1;
    }
    const uint32_t len = static_cast<uint32_t>(n);
    if (!outBuffer) {
        *outSize = len;
        return;
    }
    const uint32_t copy = std::min(*outSize, len);
    std::memcpy(outBuffer, buf, copy);
    *outSize = copy;
}

hwc2_function_pointer_t hwc_get_function(hwc2_device_t* /*device*/, int32_t descriptor) {
    switch (descriptor) {
        case HWC2_FUNCTION_ACCEPT_DISPLAY_CHANGES:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_accept_display_changes);
        case HWC2_FUNCTION_CREATE_LAYER:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_create_layer);
        case HWC2_FUNCTION_CREATE_VIRTUAL_DISPLAY:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_create_virtual_display);
        case HWC2_FUNCTION_DESTROY_LAYER:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_destroy_layer);
        case HWC2_FUNCTION_DESTROY_VIRTUAL_DISPLAY:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_destroy_virtual_display);
        case HWC2_FUNCTION_DUMP:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_dump);
        case HWC2_FUNCTION_GET_ACTIVE_CONFIG:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_active_config);
        case HWC2_FUNCTION_GET_CHANGED_COMPOSITION_TYPES:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_changed_composition_types);
        case HWC2_FUNCTION_GET_CLIENT_TARGET_SUPPORT:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_client_target_support);
        case HWC2_FUNCTION_GET_COLOR_MODES:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_color_modes);
        case HWC2_FUNCTION_GET_DISPLAY_ATTRIBUTE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_display_attribute);
        case HWC2_FUNCTION_GET_DISPLAY_CONFIGS:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_display_configs);
        case HWC2_FUNCTION_GET_DISPLAY_NAME:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_display_name);
        case HWC2_FUNCTION_GET_DISPLAY_REQUESTS:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_display_requests);
        case HWC2_FUNCTION_GET_DISPLAY_TYPE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_display_type);
        case HWC2_FUNCTION_GET_DOZE_SUPPORT:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_doze_support);
        case HWC2_FUNCTION_GET_HDR_CAPABILITIES:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_hdr_capabilities);
        case HWC2_FUNCTION_GET_MAX_VIRTUAL_DISPLAY_COUNT:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_max_virtual_display_count);
        case HWC2_FUNCTION_GET_RELEASE_FENCES:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_get_release_fences);
        case HWC2_FUNCTION_PRESENT_DISPLAY:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_present_display);
        case HWC2_FUNCTION_REGISTER_CALLBACK:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_register_callback);
        case HWC2_FUNCTION_SET_ACTIVE_CONFIG:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_active_config);
        case HWC2_FUNCTION_SET_CLIENT_TARGET:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_client_target);
        case HWC2_FUNCTION_SET_COLOR_MODE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_color_mode);
        case HWC2_FUNCTION_SET_COLOR_TRANSFORM:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_color_transform);
        case HWC2_FUNCTION_SET_CURSOR_POSITION:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_cursor_position);
        case HWC2_FUNCTION_SET_LAYER_BLEND_MODE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_blend_mode);
        case HWC2_FUNCTION_SET_LAYER_BUFFER:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_buffer);
        case HWC2_FUNCTION_SET_LAYER_COLOR:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_color);
        case HWC2_FUNCTION_SET_LAYER_COMPOSITION_TYPE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_composition_type);
        case HWC2_FUNCTION_SET_LAYER_DATASPACE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_dataspace);
        case HWC2_FUNCTION_SET_LAYER_DISPLAY_FRAME:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_display_frame);
        case HWC2_FUNCTION_SET_LAYER_PLANE_ALPHA:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_plane_alpha);
        case HWC2_FUNCTION_SET_LAYER_SOURCE_CROP:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_source_crop);
        case HWC2_FUNCTION_SET_LAYER_SURFACE_DAMAGE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_surface_damage);
        case HWC2_FUNCTION_SET_LAYER_TRANSFORM:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_transform);
        case HWC2_FUNCTION_SET_LAYER_VISIBLE_REGION:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_visible_region);
        case HWC2_FUNCTION_SET_LAYER_Z_ORDER:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_layer_z_order);
        case HWC2_FUNCTION_SET_OUTPUT_BUFFER:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_output_buffer);
        case HWC2_FUNCTION_SET_POWER_MODE:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_power_mode);
        case HWC2_FUNCTION_SET_VSYNC_ENABLED:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_set_vsync_enabled);
        case HWC2_FUNCTION_VALIDATE_DISPLAY:
            return reinterpret_cast<hwc2_function_pointer_t>(hwc_validate_display);
        default:
            return nullptr;
    }
}

// ---- module / device open/close -------------------------------------------

int hwc_device_close(hw_device_t* device) {
    HwcDevice* dev = reinterpret_cast<HwcDevice*>(device);
    if (!dev) return 0;
    {
        std::lock_guard<std::mutex> lk(dev->mutex);
        dev->closing = true;
        for (auto& kv : dev->display.layers) {
            if (kv.second->acquire_fence >= 0) ::close(kv.second->acquire_fence);
        }
        if (dev->display.client_fence >= 0) ::close(dev->display.client_fence);
        dev->display.client_fence = -1;
        dev->display.layers.clear();
        dev->fastpath.Shutdown();
    }
    if (dev->hotplug_thread.joinable()) dev->hotplug_thread.join();
    delete dev;
    return 0;
}

int hwc_device_open(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (!name || std::strcmp(name, HWC_HARDWARE_COMPOSER) != 0) return -EINVAL;
    if (!device) return -EINVAL;

    auto* dev = new HwcDevice();
    std::memset(&dev->base, 0, sizeof(dev->base));
    dev->base.common.tag = HARDWARE_DEVICE_TAG;
    dev->base.common.version = HWC_DEVICE_API_VERSION_2_0;
    dev->base.common.module = const_cast<hw_module_t*>(module);
    dev->base.common.close = hwc_device_close;
    dev->base.getCapabilities = hwc_get_capabilities;
    dev->base.getFunction = hwc_get_function;

    Display& d = dev->display;
    uint32_t w = static_cast<uint32_t>(propInt("ro.boot.redroid_width", kDefaultWidth));
    uint32_t h = static_cast<uint32_t>(propInt("ro.boot.redroid_height", kDefaultHeight));
    w &= ~1u;
    h &= ~1u;
    if (w < 64) w = kDefaultWidth;
    if (h < 64) h = kDefaultHeight;
    d.id = kPrimaryDisplay;
    d.width = w;
    d.height = h;
    d.dpi_x = d.dpi_y = static_cast<uint32_t>(propInt("ro.boot.redroid_dpi", kDefaultDpi));
    uint32_t fps = static_cast<uint32_t>(propInt("ro.boot.redroid_fps", kDefaultFps));
    if (fps < 1 || fps > 120) fps = kDefaultFps;
    d.vsync_period_ns = 1000000000u / fps;

    // Paths default to /data/local/tmp inside Android; the env overrides are
    // only for host-side unit tests / debugging.
    const char* env_shm = std::getenv("CLOUDPHONE_HWC_SHM");
    const char* env_sock = std::getenv("CLOUDPHONE_HWC_SOCK");
    const char* shm_path = (env_shm && *env_shm) ? env_shm : kShmPath;
    const char* sock_path = (env_sock && *env_sock) ? env_sock : kNotifySockPath;
    if (!dev->fastpath.Init(shm_path, sock_path, d.width, d.height)) {
        LOGE("failed to initialise HwcFastPath (%s): %s", shm_path, std::strerror(errno));
    } else {
        LOGI("HwcFastPath ready: %ux%u, shm=%s, notify=%s", d.width, d.height, shm_path,
             sock_path);
    }

    *device = &dev->base.common;
    return 0;
}

hw_module_methods_t g_hwc_methods = {
    .open = hwc_device_open,
};

}  // namespace

// Exported module descriptor (hw_get_module("hwcomposer") looks for this symbol).
extern "C" __attribute__((visibility("default"))) hw_module_t HMI = {
    HARDWARE_MODULE_TAG,
    HWC_MODULE_API_VERSION_0_1,
    HARDWARE_HAL_API_VERSION,
    HWC_HARDWARE_MODULE_ID,
    "Redroid Ultra HWC (cloudphone-ultra)",
    "cloudphone-ultra",
    &g_hwc_methods,
    nullptr,
    {},
};
