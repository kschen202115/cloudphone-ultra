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
//        - buffer layers: RGBA8888/RGBX_8888 gralloc.redroid handle whose
//          encoded width/height match its allocation size (full-buffer source
//          crop), any of the 8 flip/rotate transforms, arbitrary scaling to the
//          display frame, plane alpha, and blend modes NONE / PREMULTIPLIED /
//          COVERAGE
//        - solid-color layers (setLayerColor), drawn directly
//     If yes  -> every layer is validated as DEVICE (solid-color layers stay
//                SOLID_COLOR).  presentDisplay() composites only the dirty
//                damage bounding box in software, skips regions hidden by
//                opaque layers, converts it to I420 in shared memory and
//                publishes it.
//     If not  -> every layer is validated as CLIENT; SurfaceFlinger renders
//                them into the client target (SwiftShader GL) and
//                presentDisplay() converts the client target buffer directly.
//                The first failing layer and the reason are logged (throttled)
//                and counted in dumpsys.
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
#include "client_render_protocol.h"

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
constexpr const char* kLayerShmPath = "/data/local/tmp/hwc_layers.shm";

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

struct CachedBufferDims {
    const void* handle = nullptr;
    int fd = -1;
    int size = 0;
    int w = 0, h = 0, stride_px = 0;
};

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
    bool has_color = false;

    // State fingerprint used to detect geometry changes between presents.
    uint64_t fingerprint = 0;
    bool state_dirty = true;

    // Full-buffer dimensions learned from full-frame crops of this layer's
    // gralloc handles (the handle itself has no width/height/stride).  Allows
    // exact rendering of SurfaceFlinger's animated sub-rectangle crops.
    mutable std::vector<CachedBufferDims> dims_cache;

    // Client-layer export bookkeeping (tracks buffer updates to avoid
    // re-uploading static layers on every frame).
    bool export_has_state = false;
    bool export_was_invisible = false;
    bool buffer_dirty = true;
    int export_w = 0, export_h = 0;
};

struct Rect {
    int l = 0, t = 0, r = 0, b = 0;
};

inline bool rectEmpty(const Rect& x) { return x.r <= x.l || x.b <= x.t; }

inline Rect rectIntersect(const Rect& a, const Rect& b) {
    Rect out{std::max(a.l, b.l), std::max(a.t, b.t), std::min(a.r, b.r), std::min(a.b, b.b)};
    if (rectEmpty(out)) out = {0, 0, 0, 0};
    return out;
}

inline std::vector<Rect> rectIntersectRegion(const std::vector<Rect>& region, const Rect& clip) {
    std::vector<Rect> out;
    for (const Rect& r : region) {
        Rect x = rectIntersect(r, clip);
        if (!rectEmpty(x)) out.push_back(x);
    }
    return out;
}

inline std::vector<Rect> rectSubtract(const std::vector<Rect>& region, const Rect& cover) {
    std::vector<Rect> out;
    for (const Rect& r : region) {
        Rect in = rectIntersect(r, cover);
        if (rectEmpty(in)) {
            out.push_back(r);
            continue;
        }
        if (r.l < in.l) out.push_back({r.l, r.t, in.l, r.b});
        if (in.r < r.r) out.push_back({in.r, r.t, r.r, r.b});
        if (r.t < in.t) out.push_back({in.l, r.t, in.r, in.t});
        if (in.b < r.b) out.push_back({in.l, in.b, in.r, r.b});
    }
    return out;
}

// Everything the software compositor needs to draw one layer.  A plan is
// either a solid-color layer (no buffer) or a full-buffer RGBA layer that can
// be scaled, cropped-by-frame, rotated/flipped and alpha-blended in software.
struct LayerPlan {
    bool valid = false;
    bool solid = false;
    bool opaque = false;     // covers its whole frame without blending
    bool invisible = false;  // alpha == 0, nothing to draw
    bool direct = false;     // 1:1, un-transformed source -> fast row path
    bool unit_scale = false; // 1:1 after flip/rotation -> exact nearest mapping

    int frame_l = 0, frame_t = 0, frame_w = 0, frame_h = 0;

    HandleInfo handle;
    int buf_w = 0, buf_h = 0, stride_px = 0;
    int crop_l = 0, crop_t = 0, crop_r = 0, crop_b = 0;  // source crop inside buffer
    int32_t transform = kTransformNone;
    int32_t blend = HWC2_BLEND_MODE_NONE;
    int pa255 = 255;  // plane alpha quantised to 0..255

    // Solid color (color.rgb is blended with alpha = color.a * plane_alpha).
    uint8_t cr = 0, cg = 0, cb = 0, ca = 255;
    int solid_alpha = 255;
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
    bool has_color_transform = false;
    bool state_changed = true;
    bool force_full_frame = true;  // sticky: layer added/removed since last present
    std::vector<std::pair<hwc2_layer_t, int32_t>> changed_types;
    std::vector<std::pair<hwc2_layer_t, int32_t>> frame_types;  // (layer, validated type)

    // Client target (only used in CLIENT fallback mode).
    buffer_handle_t client_target = nullptr;
    int32_t client_fence = -1;
    std::vector<hwc_rect_t> client_damage;
    bool ct_exported = false;
    int ct_export_w = 0, ct_export_h = 0;

    // Client-fallback diagnostics (throttled logging + dumpsys).
    std::string fallback_reason;  // last failure, e.g. "layer 7: no buffer"
    uint64_t fallback_log_ms = 0;
    uint64_t validate_log_ms = 0;
    int last_logged_mode = -1;  // 0 = CLIENT, 1 = DEVICE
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
    uint64_t frames_solid = 0;
    uint64_t frames_scaled = 0;
    uint64_t frames_transformed = 0;
    uint64_t frames_blended = 0;
    std::map<std::string, uint64_t> fallback_counts;  // failed layer plans by reason

    // Client-side WebGPU/WebGL2 layer stream shared memory ring.
    int layer_shm_fd = -1;
    uint8_t* layer_shm_base = nullptr;
    size_t layer_shm_size = 0;
    cpcr::LayerShmControl* layer_ctrl = nullptr;
    uint32_t layer_slot_size = 0;
    uint32_t layer_slot_count = cpcr::kMaxSlots;
    bool layer_mode_active = false;
    bool layer_need_keyframe = true;
    uint64_t layer_seq = 0;
    uint64_t layer_frames = 0;
    uint64_t layer_keyframes = 0;
    uint64_t layer_bytes = 0;
    uint64_t layer_overflow = 0;
    std::vector<uint8_t> layer_pack_buf;
    std::vector<uint8_t> layer_lz4_buf;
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

int32_t dupFence(int32_t fd) {
    if (fd < 0) return -1;
    int32_t duped = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (duped < 0) {
        LOGW("dupFence(%d) failed: %s", fd, std::strerror(errno));
    }
    return duped;
}

void waitAndCloseFence(int32_t fd, int timeout_ms = 100) {
    if (fd < 0) return;
    pollfd pfd{fd, POLLIN, 0};
    (void)::poll(&pfd, 1, timeout_ms);
    ::close(fd);
}

// ---------------------------------------------------------------------------
// Layer planning / software compositor helpers
// ---------------------------------------------------------------------------

inline bool integralFloat(float v) {
    return std::isfinite(v) && std::fabs(v - std::round(v)) < 1e-3f;
}

inline uint64_t nowMs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// Normalised source coordinates (u,v) -> normalised output frame coordinates
// (U,V) for the HWC transform bitmask (FLIP_H=1, FLIP_V=2, ROT_90=4).  With
// ROT_90 the output frame's width and height are swapped.  Matches
// android::ui::Transform::set(flags, w, h).
inline void forwardTransform(int32_t t, float u, float v, float* U, float* V) {
    switch (t & 7) {
        case 0: *U = u; *V = v; break;
        case 1: *U = 1.0f - u; *V = v; break;
        case 2: *U = u; *V = 1.0f - v; break;
        case 3: *U = 1.0f - u; *V = 1.0f - v; break;
        case 4: *U = 1.0f - v; *V = u; break;
        case 5: *U = 1.0f - v; *V = 1.0f - u; break;
        case 6: *U = v; *V = u; break;
        default: *U = v; *V = 1.0f - u; break;
    }
}

// Inverse mapping for one destination row: (U, V) -> (u, v), where U advances
// by dU per destination pixel.
inline void inverseRowStart(int32_t t, float U, float V, float dU, float* u, float* v,
                            float* du, float* dv) {
    switch (t & 7) {
        case 0: *u = U; *v = V; *du = dU; *dv = 0.0f; break;
        case 1: *u = 1.0f - U; *v = V; *du = -dU; *dv = 0.0f; break;
        case 2: *u = U; *v = 1.0f - V; *du = dU; *dv = 0.0f; break;
        case 3: *u = 1.0f - U; *v = 1.0f - V; *du = -dU; *dv = 0.0f; break;
        case 4: *u = V; *v = 1.0f - U; *du = 0.0f; *dv = -dU; break;
        case 5: *u = 1.0f - V; *v = 1.0f - U; *du = 0.0f; *dv = -dU; break;
        case 6: *u = V; *v = U; *du = 0.0f; *dv = dU; break;
        default: *u = 1.0f - V; *v = U; *du = 0.0f; *dv = dU; break;
    }
}

// Build a render plan.  Returns false with a human-readable (constant) reason
// when the layer must fall back to SurfaceFlinger (software GL / SwiftShader)
// composition.  `want_solid` is true only for HWC2_COMPOSITION_SOLID_COLOR.
bool makeLayerPlan(const Layer& l, bool want_solid, int disp_w, int disp_h, LayerPlan* out,
                   const char** reason) {
    *out = LayerPlan();
    if (reason) *reason = "unknown";
    (void)disp_w;
    (void)disp_h;

    if (!std::isfinite(l.plane_alpha)) {
        if (reason) *reason = "non-finite plane alpha";
        return false;
    }
    const float pa = std::max(0.0f, std::min(1.0f, l.plane_alpha));
    out->pa255 = static_cast<int>(std::lround(pa * 255.0f));
    if (l.blend_mode != HWC2_BLEND_MODE_NONE && l.blend_mode != HWC2_BLEND_MODE_PREMULTIPLIED &&
        l.blend_mode != HWC2_BLEND_MODE_COVERAGE) {
        if (reason) *reason = "unsupported blend mode";
        return false;
    }
    out->blend = l.blend_mode;

    const int64_t fl = l.display_frame.left;
    const int64_t ft = l.display_frame.top;
    const int64_t fr = l.display_frame.right;
    const int64_t fb = l.display_frame.bottom;
    const int64_t fw = fr - fl;
    const int64_t fh = fb - ft;
    constexpr int64_t kCoordLimit = 1 << 20;
    if (fw <= 0 || fh <= 0) {
        if (reason) *reason = "empty display frame";
        return false;
    }
    if (fl < -kCoordLimit || ft < -kCoordLimit || fr > kCoordLimit || fb > kCoordLimit ||
        fw > kCoordLimit || fh > kCoordLimit) {
        if (reason) *reason = "display frame out of range";
        return false;
    }
    out->frame_l = static_cast<int>(fl);
    out->frame_t = static_cast<int>(ft);
    out->frame_w = static_cast<int>(fw);
    out->frame_h = static_cast<int>(fh);

    // A layer whose plane alpha is 0 is invisible (SurfaceFlinger uses this
    // for skipped layers), even when blend mode is NONE.
    if (out->pa255 <= 0) {
        out->invisible = true;
    }

    if (want_solid) {
        out->solid = true;
        out->valid = true;
        out->cr = l.color.r;
        out->cg = l.color.g;
        out->cb = l.color.b;
        out->ca = l.color.a;
        if (l.blend_mode == HWC2_BLEND_MODE_NONE) {
            out->solid_alpha = out->invisible ? 0 : 255;
        } else {
            out->solid_alpha = (static_cast<int>(l.color.a) * out->pa255 + 127) / 255;
            out->ca = static_cast<uint8_t>(out->solid_alpha);
        }
        out->invisible = (out->solid_alpha <= 0);
        out->opaque = (out->solid_alpha >= 255);
        return true;
    }

    if (!l.buffer) {
        if (reason) *reason = "no buffer";
        return false;
    }
    if (l.transform < 0 || l.transform > 7) {
        if (reason) *reason = "unsupported transform";
        return false;
    }
    out->transform = l.transform;

    const float clf = l.source_crop.left;
    const float ctf = l.source_crop.top;
    const float crf = l.source_crop.right;
    const float cbf = l.source_crop.bottom;
    if (!std::isfinite(clf) || !std::isfinite(ctf) || !std::isfinite(crf) || !std::isfinite(cbf) ||
        !(crf > clf) || !(cbf > ctf)) {
        if (reason) *reason = "invalid source crop";
        return false;
    }
    if (!integralFloat(clf) || !integralFloat(ctf) || !integralFloat(crf) || !integralFloat(cbf)) {
        if (reason) *reason = "fractional source crop";
        return false;
    }
    const int crop_l = static_cast<int>(std::lround(clf));
    const int crop_t = static_cast<int>(std::lround(ctf));
    const int crop_r = static_cast<int>(std::lround(crf));
    const int crop_b = static_cast<int>(std::lround(cbf));
    const int cw = crop_r - crop_l;
    const int ch = crop_b - crop_t;
    if (crop_l < 0 || crop_t < 0 || cw <= 0 || ch <= 0) {
        if (reason) *reason = "empty source crop";
        return false;
    }
    if (crop_r > (1 << 20) || crop_b > (1 << 20)) {
        if (reason) *reason = "oversized source buffer";
        return false;
    }

    HandleInfo hi;
    if (!getHandleInfo(l.buffer, &hi)) {
        if (reason) *reason = "unrecognised gralloc handle";
        return false;
    }
    // gralloc.redroid allocation: stride = align(w, 2), height padded to even,
    // size = roundPage(align(h, 2) * stride * 4 + 4).  The handle has no
    // width/height/stride/format, so a crop starting at (0,0) whose size
    // matches the allocation is treated as the full buffer and remembered per
    // handle.  SurfaceFlinger's transition animations then crop a sub-rectangle
    // of that same buffer (wallpaper zoom, navigation bar rotation), which can
    // be rendered exactly using the cached full dimensions.
    auto roundedAlloc = [](uint64_t w, uint64_t h) -> uint64_t {
        const uint64_t stride = (w + 1ull) & ~1ull;
        const uint64_t padded_h = (h + 1ull) & ~1ull;
        const uint64_t raw = padded_h * stride * 4ull + 4ull;
        return (raw + 4095ull) & ~4095ull;
    };

    int full_w = 0, full_h = 0, stride_px = 0;
    bool have_dims = false;
    if (crop_l == 0 && crop_t == 0 &&
        roundedAlloc(static_cast<uint64_t>(crop_r), static_cast<uint64_t>(crop_b)) ==
            static_cast<uint64_t>(hi.size)) {
        full_w = crop_r;
        full_h = crop_b;
        stride_px = (full_w + 1) & ~1;
        have_dims = true;
        CachedBufferDims entry;
        entry.handle = l.buffer;
        entry.fd = hi.fd;
        entry.size = hi.size;
        entry.w = full_w;
        entry.h = full_h;
        entry.stride_px = stride_px;
        auto& cache = l.dims_cache;
        bool found = false;
        for (CachedBufferDims& e : cache) {
            if (e.handle == entry.handle && e.fd == entry.fd && e.size == entry.size) {
                e = entry;
                found = true;
                break;
            }
        }
        if (!found) {
            if (cache.size() >= 8) cache.erase(cache.begin());
            cache.push_back(entry);
        }
    } else {
        for (const CachedBufferDims& e : l.dims_cache) {
            if (e.handle == l.buffer && e.fd == hi.fd && e.size == hi.size && crop_r <= e.w &&
                crop_b <= e.h && e.stride_px == ((e.w + 1) & ~1) &&
                roundedAlloc(static_cast<uint64_t>(e.w), static_cast<uint64_t>(e.h)) ==
                    static_cast<uint64_t>(hi.size)) {
                full_w = e.w;
                full_h = e.h;
                stride_px = e.stride_px;
                have_dims = true;
                break;
            }
        }
    }
    if (!have_dims) {
        if (reason) {
            *reason = (crop_l != 0 || crop_t != 0) ? "sub-rect source crop"
                                                   : "non-RGBA buffer or size mismatch";
        }
        return false;
    }
    const uint64_t pixel_bytes =
        static_cast<uint64_t>((full_h + 1) & ~1) * static_cast<uint64_t>(stride_px) * 4ull;
    if (static_cast<uint64_t>(hi.offset) + pixel_bytes > static_cast<uint64_t>(hi.size)) {
        if (reason) *reason = "buffer offset out of range";
        return false;
    }

    out->valid = true;
    out->handle = hi;
    out->buf_w = full_w;
    out->buf_h = full_h;
    out->stride_px = stride_px;
    out->crop_l = crop_l;
    out->crop_t = crop_t;
    out->crop_r = crop_r;
    out->crop_b = crop_b;
    // blend NONE ignores per-pixel alpha and plane alpha (SurfaceFlinger only
    // sets sub-1 plane alpha with PREMULTIPLIED/COVERAGE; alpha 0 is skipped).
    out->opaque = (l.blend_mode == HWC2_BLEND_MODE_NONE) && !out->invisible;
    out->direct = (l.transform == kTransformNone && cw == out->frame_w && ch == out->frame_h);
    const bool rot90 = (l.transform & 4) != 0;
    const int scaled_w = rot90 ? ch : cw;
    const int scaled_h = rot90 ? cw : ch;
    out->unit_scale = (scaled_w == out->frame_w && scaled_h == out->frame_h);
    return true;
}

// Geometry/content-property fingerprint used to detect changes that require a
// full-frame recomposition.  Buffer handles are deliberately excluded: a new
// buffer with the same geometry is normal per-frame content update and is
// driven by surface damage instead.
uint64_t layerFingerprint(const Layer& l) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    auto mixFloat = [&mix](float v, float scale) {
        int64_t q = 0;
        if (!std::isfinite(v)) {
            q = 0x5a5a5a5aLL;
        } else {
            const float c = std::max(-1000000.0f, std::min(1000000.0f, v));
            q = static_cast<int64_t>(std::llround(static_cast<double>(c) * scale));
        }
        mix(static_cast<uint64_t>(q));
    };
    mix(l.z);
    mix(l.blend_mode);
    mix(l.transform);
    mix(l.color.r);
    mix(l.color.g);
    mix(l.color.b);
    mix(l.color.a);
    mix(static_cast<uint32_t>(l.display_frame.left));
    mix(static_cast<uint32_t>(l.display_frame.top));
    mix(static_cast<uint32_t>(l.display_frame.right));
    mix(static_cast<uint32_t>(l.display_frame.bottom));
    mixFloat(l.source_crop.left, 8.0f);
    mixFloat(l.source_crop.top, 8.0f);
    mixFloat(l.source_crop.right, 8.0f);
    mixFloat(l.source_crop.bottom, 8.0f);
    mixFloat(l.plane_alpha, 1000.0f);
    return h;
}

// ---------------------------------------------------------------------------
// Pixel blending / drawing
// ---------------------------------------------------------------------------

inline void blendPixel(uint8_t* d, int sr, int sg, int sb, int sa, int32_t blend, int pa) {
    if (blend == HWC2_BLEND_MODE_NONE) {
        d[0] = hwcfast::clamp_u8(sr);
        d[1] = hwcfast::clamp_u8(sg);
        d[2] = hwcfast::clamp_u8(sb);
        d[3] = 255;
        return;
    }
    if (pa <= 0) return;
    const int aeff = (sa * pa + 127) / 255;
    const int inv = 255 - aeff;
    if (blend == HWC2_BLEND_MODE_PREMULTIPLIED) {
        // Source is already premultiplied by its per-pixel alpha; even if sa==0,
        // non-zero RGB represents additive glow and must not be dropped.
        if (aeff <= 0 && sr == 0 && sg == 0 && sb == 0) return;
        d[0] = hwcfast::clamp_u8((sr * pa + d[0] * inv + 127) / 255);
        d[1] = hwcfast::clamp_u8((sg * pa + d[1] * inv + 127) / 255);
        d[2] = hwcfast::clamp_u8((sb * pa + d[2] * inv + 127) / 255);
    } else {
        // COVERAGE: source colour is straight (not premultiplied).
        if (aeff <= 0) return;
        d[0] = hwcfast::clamp_u8((sr * aeff + d[0] * inv + 127) / 255);
        d[1] = hwcfast::clamp_u8((sg * aeff + d[1] * inv + 127) / 255);
        d[2] = hwcfast::clamp_u8((sb * aeff + d[2] * inv + 127) / 255);
    }
    d[3] = 255;
}

inline void blendPremulRowPlane(uint8_t* dst, const uint8_t* src, int w, int pa) {
    if (pa >= 255) {
        blendPremulRow(dst, src, w);
        return;
    }
    if (pa <= 0) return;
    for (int x = 0; x < w; ++x) {
        const uint8_t* s = src + static_cast<size_t>(x) * 4;
        uint8_t* d = dst + static_cast<size_t>(x) * 4;
        blendPixel(d, s[0], s[1], s[2], s[3], HWC2_BLEND_MODE_PREMULTIPLIED, pa);
    }
}

inline void blendCoverageRow(uint8_t* dst, const uint8_t* src, int w, int pa) {
    if (pa <= 0) return;
    for (int x = 0; x < w; ++x) {
        const uint8_t* s = src + static_cast<size_t>(x) * 4;
        uint8_t* d = dst + static_cast<size_t>(x) * 4;
        blendPixel(d, s[0], s[1], s[2], s[3], HWC2_BLEND_MODE_COVERAGE, pa);
    }
}

inline void sampleBilinear(const uint8_t* base, int stride_bytes, int bw, int bh, float sx,
                           float sy, uint8_t out[4]) {
    const float max_x = static_cast<float>(bw - 1);
    const float max_y = static_cast<float>(bh - 1);
    if (sx < 0.0f) sx = 0.0f; else if (sx > max_x) sx = max_x;
    if (sy < 0.0f) sy = 0.0f; else if (sy > max_y) sy = max_y;
    const int x0 = static_cast<int>(sx);
    const int y0 = static_cast<int>(sy);
    const int x1 = (x0 + 1 < bw) ? x0 + 1 : x0;
    const int y1 = (y0 + 1 < bh) ? y0 + 1 : y0;
    int fx = static_cast<int>((sx - static_cast<float>(x0)) * 256.0f + 0.5f);
    int fy = static_cast<int>((sy - static_cast<float>(y0)) * 256.0f + 0.5f);
    if (fx > 256) fx = 256;
    if (fy > 256) fy = 256;
    const int ifx = 256 - fx, ify = 256 - fy;
    const int w00 = ifx * ify, w01 = fx * ify, w10 = ifx * fy, w11 = fx * fy;
    const uint8_t* p00 =
        base + static_cast<size_t>(y0) * stride_bytes + static_cast<size_t>(x0) * 4;
    const uint8_t* p01 =
        base + static_cast<size_t>(y0) * stride_bytes + static_cast<size_t>(x1) * 4;
    const uint8_t* p10 =
        base + static_cast<size_t>(y1) * stride_bytes + static_cast<size_t>(x0) * 4;
    const uint8_t* p11 =
        base + static_cast<size_t>(y1) * stride_bytes + static_cast<size_t>(x1) * 4;
    for (int c = 0; c < 4; ++c) {
        const int v = p00[c] * w00 + p01[c] * w01 + p10[c] * w10 + p11[c] * w11;
        out[c] = static_cast<uint8_t>((v + 32768) >> 16);
    }
}

// Draw one buffer layer into `comp` for a screen-space clip rectangle that is
// already inside the display, the layer frame (clipped) and the damage box.
bool drawBufferRegion(const LayerPlan& p, const uint8_t* base, uint8_t* comp, int disp_w,
                      const Rect& clip) {
    const int width = clip.r - clip.l;
    const int rows = clip.b - clip.t;
    if (width <= 0 || rows <= 0) return true;
    const int stride_bytes = p.stride_px * 4;
    uint8_t* dst0 =
        comp + static_cast<size_t>(clip.t) * disp_w * 4 + static_cast<size_t>(clip.l) * 4;

    if (p.direct) {
        const int sx0 = clip.l - p.frame_l;
        const int sy0 = clip.t - p.frame_t;
        if (sx0 < 0 || sy0 < 0 || sx0 + width > p.crop_r - p.crop_l ||
            sy0 + rows > p.crop_b - p.crop_t)
            return false;
        const uint8_t* src = base + static_cast<size_t>(p.crop_t + sy0) * stride_bytes +
                             static_cast<size_t>(p.crop_l + sx0) * 4;
        uint8_t* dst = dst0;
        for (int y = 0; y < rows; ++y) {
            if (p.blend == HWC2_BLEND_MODE_NONE) {
                std::memcpy(dst, src, static_cast<size_t>(width) * 4);
            } else if (p.blend == HWC2_BLEND_MODE_PREMULTIPLIED) {
                blendPremulRowPlane(dst, src, width, p.pa255);
            } else {
                blendCoverageRow(dst, src, width, p.pa255);
            }
            dst += static_cast<size_t>(disp_w) * 4;
            src += stride_bytes;
        }
        return true;
    }

    const int cw = p.crop_r - p.crop_l;
    const int ch = p.crop_b - p.crop_t;
    const float dU = 1.0f / static_cast<float>(p.frame_w);
    if (p.unit_scale) {
        // Exact 1:1 flip/rotation: every destination pixel maps onto a whole
        // source pixel, so nearest sampling is exact and much cheaper.
        for (int y = clip.t; y < clip.b; ++y) {
            const float V =
                (static_cast<float>(y - p.frame_t) + 0.5f) / static_cast<float>(p.frame_h);
            const float U0 =
                (static_cast<float>(clip.l - p.frame_l) + 0.5f) / static_cast<float>(p.frame_w);
            float u, v, du, dv;
            inverseRowStart(p.transform, U0, V, dU, &u, &v, &du, &dv);
            float sx = u * static_cast<float>(cw);
            float sy = v * static_cast<float>(ch);
            const float dsx = du * static_cast<float>(cw);
            const float dsy = dv * static_cast<float>(ch);
            uint8_t* drow = comp + static_cast<size_t>(y) * disp_w * 4 +
                           static_cast<size_t>(clip.l) * 4;
            for (int x = 0; x < width; ++x) {
                int ix = static_cast<int>(std::floor(sx));
                int iy = static_cast<int>(std::floor(sy));
                if (ix < 0) ix = 0; else if (ix >= cw) ix = cw - 1;
                if (iy < 0) iy = 0; else if (iy >= ch) iy = ch - 1;
                const uint8_t* s = base + static_cast<size_t>(p.crop_t + iy) * stride_bytes +
                                   static_cast<size_t>(p.crop_l + ix) * 4;
                blendPixel(drow, s[0], s[1], s[2], s[3], p.blend, p.pa255);
                drow += 4;
                sx += dsx;
                sy += dsy;
            }
        }
        return true;
    }

    // Scaled / bilinear path.
    const uint8_t* crop_base =
        base + static_cast<size_t>(p.crop_t) * stride_bytes + static_cast<size_t>(p.crop_l) * 4;
    for (int y = clip.t; y < clip.b; ++y) {
        const float V = (static_cast<float>(y - p.frame_t) + 0.5f) / static_cast<float>(p.frame_h);
        const float U0 =
            (static_cast<float>(clip.l - p.frame_l) + 0.5f) / static_cast<float>(p.frame_w);
        float u, v, du, dv;
        inverseRowStart(p.transform, U0, V, dU, &u, &v, &du, &dv);
        float sx = u * static_cast<float>(cw) - 0.5f;
        float sy = v * static_cast<float>(ch) - 0.5f;
        const float dsx = du * static_cast<float>(cw);
        const float dsy = dv * static_cast<float>(ch);
        uint8_t* drow =
            comp + static_cast<size_t>(y) * disp_w * 4 + static_cast<size_t>(clip.l) * 4;
        for (int x = 0; x < width; ++x) {
            uint8_t s[4];
            sampleBilinear(crop_base, stride_bytes, cw, ch, sx, sy, s);
            blendPixel(drow, s[0], s[1], s[2], s[3], p.blend, p.pa255);
            drow += 4;
            sx += dsx;
            sy += dsy;
        }
    }
    return true;
}

void drawSolidRegion(const LayerPlan& p, uint8_t* comp, int disp_w, const Rect& clip) {
    const int width = clip.r - clip.l;
    if (width <= 0 || clip.b <= clip.t || p.solid_alpha <= 0) return;
    if (p.opaque || p.solid_alpha >= 255) {
        // Little-endian RGBA packed word (matches the 0xFF000000 black fill).
        const uint32_t val = static_cast<uint32_t>(p.cr) | (static_cast<uint32_t>(p.cg) << 8) |
                             (static_cast<uint32_t>(p.cb) << 16) | 0xFF000000u;
        for (int y = clip.t; y < clip.b; ++y) {
            uint32_t* row =
                reinterpret_cast<uint32_t*>(comp + static_cast<size_t>(y) * disp_w * 4);
            std::fill(row + clip.l, row + clip.r, val);
        }
        return;
    }
    const int a = p.solid_alpha, inv = 255 - a;
    for (int y = clip.t; y < clip.b; ++y) {
        uint8_t* d = comp + static_cast<size_t>(y) * disp_w * 4 + static_cast<size_t>(clip.l) * 4;
        for (int x = 0; x < width; ++x) {
            d[0] = hwcfast::clamp_u8((p.cr * a + d[0] * inv + 127) / 255);
            d[1] = hwcfast::clamp_u8((p.cg * a + d[1] * inv + 127) / 255);
            d[2] = hwcfast::clamp_u8((p.cb * a + d[2] * inv + 127) / 255);
            d[3] = 255;
            d += 4;
        }
    }
}

// ---------------------------------------------------------------------------
// Visibility (opaque occlusion) and damage tracking
// ---------------------------------------------------------------------------

void collapseRegion(std::vector<Rect>* region) {
    if (region->size() <= 1) return;
    Rect b = (*region)[0];
    for (size_t i = 1; i < region->size(); ++i) {
        const Rect& r = (*region)[i];
        b.l = std::min(b.l, r.l);
        b.t = std::min(b.t, r.t);
        b.r = std::max(b.r, r.r);
        b.b = std::max(b.b, r.b);
    }
    region->assign(1, b);
}

// For each layer, the part of the screen where it can affect the final image:
// its display frame clipped to the screen, minus every opaque layer above it.
// Returned rects are top-down disjoint-ish pieces in screen coordinates.
std::vector<std::vector<Rect>> computeVisibleRegions(const std::vector<LayerPlan>& plans,
                                                     int disp_w, int disp_h) {
    const size_t n = plans.size();
    std::vector<std::vector<Rect>> vis(n);
    std::vector<Rect> occluders;
    const Rect screen{0, 0, disp_w, disp_h};
    for (size_t k = n; k-- > 0;) {
        const LayerPlan& p = plans[k];
        if (p.invisible) continue;
        const Rect frame{p.frame_l, p.frame_t, p.frame_l + p.frame_w, p.frame_t + p.frame_h};
        const Rect clipped = rectIntersect(frame, screen);
        if (rectEmpty(clipped)) continue;
        std::vector<Rect> region{clipped};
        for (const Rect& occ : occluders) {
            region = rectSubtract(region, occ);
            if (region.empty()) break;
            // Safety valve: a bounding box can only over-draw, never drop pixels.
            if (region.size() > 64) collapseRegion(&region);
        }
        if (p.opaque) occluders.push_back(clipped);
        if (!region.empty()) vis[k] = std::move(region);
    }
    return vis;
}

void accumulateRect(Rect* acc, bool* any, const Rect& r) {
    if (rectEmpty(r)) return;
    if (!*any) {
        *acc = r;
        *any = true;
        return;
    }
    acc->l = std::min(acc->l, r.l);
    acc->t = std::min(acc->t, r.t);
    acc->r = std::max(acc->r, r.r);
    acc->b = std::max(acc->b, r.b);
}

void addDamageIntersectVis(const Rect& r, const std::vector<Rect>& vis, Rect* acc, bool* any) {
    for (const Rect& v : vis) {
        const Rect x = rectIntersect(r, v);
        if (!rectEmpty(x)) accumulateRect(acc, any, x);
    }
}

// Map a layer's pre-transform source-buffer damage rects to screen space and
// intersect them with the layer's visible region.  Per HWC2, numRects == 0 (or
// never set) means the whole buffer changed; a single empty rect means the
// layer's content is unchanged.
void addLayerDamage(const Layer& l, const LayerPlan& p, const std::vector<Rect>& vis, Rect* acc,
                    bool* any) {
    if (p.solid || vis.empty()) return;
    const Rect frame{p.frame_l, p.frame_t, p.frame_l + p.frame_w, p.frame_t + p.frame_h};
    if (!l.has_damage || l.damage.empty()) {
        addDamageIntersectVis(frame, vis, acc, any);
        return;
    }
    const int crop_w = p.crop_r - p.crop_l;
    const int crop_h = p.crop_b - p.crop_t;
    for (const hwc_rect_t& r : l.damage) {
        if (r.right <= r.left || r.bottom <= r.top) continue;  // unchanged / empty rect
        const int sx0 = std::max(p.crop_l, std::min(p.crop_r, r.left));
        const int sy0 = std::max(p.crop_t, std::min(p.crop_b, r.top));
        const int sx1 = std::max(p.crop_l, std::min(p.crop_r, r.right));
        const int sy1 = std::max(p.crop_t, std::min(p.crop_b, r.bottom));
        if (sx1 <= sx0 || sy1 <= sy0) continue;
        float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
        const float xs[4] = {static_cast<float>(sx0 - p.crop_l), static_cast<float>(sx1 - p.crop_l),
                             static_cast<float>(sx0 - p.crop_l), static_cast<float>(sx1 - p.crop_l)};
        const float ys[4] = {static_cast<float>(sy0 - p.crop_t), static_cast<float>(sy0 - p.crop_t),
                             static_cast<float>(sy1 - p.crop_t), static_cast<float>(sy1 - p.crop_t)};
        for (int k = 0; k < 4; ++k) {
            const float u = xs[k] / static_cast<float>(crop_w);
            const float v = ys[k] / static_cast<float>(crop_h);
            float U, V;
            forwardTransform(p.transform, u, v, &U, &V);
            const float dx = static_cast<float>(p.frame_l) + U * static_cast<float>(p.frame_w);
            const float dy = static_cast<float>(p.frame_t) + V * static_cast<float>(p.frame_h);
            minx = std::min(minx, dx);
            maxx = std::max(maxx, dx);
            miny = std::min(miny, dy);
            maxy = std::max(maxy, dy);
        }
        // One pixel of slack covers bilinear filter footprint.
        Rect mapped;
        mapped.l = static_cast<int>(std::floor(minx)) - 1;
        mapped.t = static_cast<int>(std::floor(miny)) - 1;
        mapped.r = static_cast<int>(std::ceil(maxx)) + 1;
        mapped.b = static_cast<int>(std::ceil(maxy)) + 1;
        addDamageIntersectVis(mapped, vis, acc, any);
    }
}

// ---------------------------------------------------------------------------
// DEVICE compositor (runs inside presentDisplay)
// ---------------------------------------------------------------------------

void presentDevice(HwcDevice* dev, Display* d, const std::vector<Layer*>& ordered, int W, int H,
                   bool full_frame) {
    const size_t n = ordered.size();
    std::vector<LayerPlan> plans(n);
    for (size_t i = 0; i < n; ++i) {
        Layer* l = ordered[i];
        const bool solid = (l->validated_composition == HWC2_COMPOSITION_SOLID_COLOR);
        const char* reason = nullptr;
        if (!makeLayerPlan(*l, solid, W, H, &plans[i], &reason)) {
            LOGE("present: layer %llu no longer composable (%s); skipping frame",
                 static_cast<unsigned long long>(l->id), reason ? reason : "unknown");
            d->force_full_frame = true;
            d->state_changed = true;
            return;
        }
    }

    const std::vector<std::vector<Rect>> vis = computeVisibleRegions(plans, W, H);

    Rect dmg;
    bool have_damage = false;
    if (full_frame) {
        dmg = Rect{0, 0, W, H};
        have_damage = true;
    } else {
        for (size_t i = 0; i < n; ++i) {
            addLayerDamage(*ordered[i], plans[i], vis[i], &dmg, &have_damage);
        }
    }
    if (!have_damage) return;  // nothing visible changed: keep the previous frame

    // ConvertRect() rounds the rectangle out to even coordinates; expand our
    // composition box the same way so no stale pixel ever leaks into I420.
    const int x0 = std::max(0, dmg.l) & ~1;
    const int y0 = std::max(0, dmg.t) & ~1;
    const int x1 = std::min(W, (dmg.r + 1) & ~1);
    const int y1 = std::min(H, (dmg.b + 1) & ~1);
    if (x1 <= x0 || y1 <= y0) return;
    const int bw = x1 - x0;
    const int bh = y1 - y0;
    const Rect ad{x0, y0, x1, y1};

    // Fastest path: topmost layer is an opaque, full-screen, untransformed 1:1
    // buffer.  Convert straight from its buffer, skipping comp_buf entirely.
    if (n > 0) {
        const LayerPlan& top = plans[n - 1];
        if (top.opaque && !top.solid && top.direct && top.frame_l == 0 && top.frame_t == 0 &&
            top.frame_w == W && top.frame_h == H) {
            void* map =
                ::mmap(nullptr, static_cast<size_t>(top.handle.size), PROT_READ, MAP_SHARED,
                       top.handle.fd, 0);
            if (map == MAP_FAILED) {
                LOGE("present: mmap top layer %llu failed: %s",
                     static_cast<unsigned long long>(ordered[n - 1]->id), std::strerror(errno));
                d->force_full_frame = true;
                d->state_changed = true;
                return;
            }
            const uint8_t* base = static_cast<const uint8_t*>(map) + top.handle.offset +
                                  static_cast<size_t>(top.crop_t) * top.stride_px * 4 +
                                  static_cast<size_t>(top.crop_l) * 4;
            const bool ok = dev->fastpath.ConvertRect(base, top.stride_px * 4, x0, y0, bw, bh);
            ::munmap(map, static_cast<size_t>(top.handle.size));
            if (ok) {
                dev->fastpath.Commit(x0, y0, bw, bh);
                ++dev->seq_published;
                if (x0 == 0 && y0 == 0 && bw == W && bh == H) ++dev->frames_full_convert;
                else ++dev->frames_dirty_convert;
            } else {
                d->force_full_frame = true;
                d->state_changed = true;
            }
            return;
        }
    }

    // General DEVICE composition inside the damage bounding box only.
    const size_t comp_size = static_cast<size_t>(W) * static_cast<size_t>(H) * 4;
    if (dev->comp_buf.size() < comp_size) dev->comp_buf.resize(comp_size);
    uint8_t* comp = dev->comp_buf.data();
    for (int y = y0; y < y1; ++y) {
        uint32_t* row = reinterpret_cast<uint32_t*>(comp + static_cast<size_t>(y) * W * 4);
        std::fill(row + x0, row + x1, 0xFF000000u);
    }

    bool has_solid = false, has_scaled = false, has_transformed = false, has_blended = false;
    for (size_t i = 0; i < n; ++i) {
        if (vis[i].empty()) continue;
        const std::vector<Rect> draws = rectIntersectRegion(vis[i], ad);
        if (draws.empty()) continue;
        const LayerPlan& p = plans[i];
        if (p.solid) {
            has_solid = true;
        } else {
            if (p.transform != kTransformNone) has_transformed = true;
            if (!p.direct && !p.unit_scale) has_scaled = true;
        }
        if (p.blend != HWC2_BLEND_MODE_NONE && !p.opaque) has_blended = true;

        if (p.solid) {
            for (const Rect& r : draws) drawSolidRegion(p, comp, W, r);
            continue;
        }
        void* map = ::mmap(nullptr, static_cast<size_t>(p.handle.size), PROT_READ, MAP_SHARED,
                           p.handle.fd, 0);
        if (map == MAP_FAILED) {
            LOGE("present: mmap layer %llu failed: %s",
                 static_cast<unsigned long long>(ordered[i]->id), std::strerror(errno));
            d->force_full_frame = true;
            d->state_changed = true;
            return;
        }
        const uint8_t* base = static_cast<const uint8_t*>(map) + p.handle.offset;
        bool ok = true;
        for (const Rect& r : draws) {
            if (!drawBufferRegion(p, base, comp, W, r)) {
                ok = false;
                break;
            }
        }
        ::munmap(map, static_cast<size_t>(p.handle.size));
        if (!ok) {
            LOGE("present: layer %llu clip out of buffer bounds; skipping frame",
                 static_cast<unsigned long long>(ordered[i]->id));
            d->force_full_frame = true;
            d->state_changed = true;
            return;
        }
    }

    if (dev->fastpath.ConvertRect(comp, W * 4, x0, y0, bw, bh)) {
        dev->fastpath.Commit(x0, y0, bw, bh);
        ++dev->seq_published;
        if (x0 == 0 && y0 == 0 && bw == W && bh == H) ++dev->frames_full_convert;
        else ++dev->frames_dirty_convert;
        if (has_solid) ++dev->frames_solid;
        if (has_scaled) ++dev->frames_scaled;
        if (has_transformed) ++dev->frames_transformed;
        if (has_blended) ++dev->frames_blended;
    } else {
        d->force_full_frame = true;
        d->state_changed = true;
    }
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
    Display* d = getDisplay(toDevice(device), display);
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    (void)matrix;
    const bool active = (hint != HAL_COLOR_TRANSFORM_IDENTITY);
    if (d->has_color_transform != active) {
        d->has_color_transform = active;
        d->state_changed = true;
    }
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
                if (pointer) {
                    // Always announce CONNECTED when a hotplug callback is
                    // registered so a restarted SurfaceFlinger sees the primary
                    // display immediately.
                    dev->hotplug_announced = true;
                    start_hotplug = true;
                } else {
                    dev->hotplug_announced = false;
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
    d->force_full_frame = true;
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
    d->force_full_frame = true;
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

    const bool prev_all_device = d->all_device;
    const int W = static_cast<int>(d->width);
    const int H = static_cast<int>(d->height);

    // Can we composite every layer ourselves?  Solid-color layers are always
    // handled; buffer layers need a plan that our CPU compositor can render
    // exactly.  SurfaceFlinger's requested composition type is only a hint
    // (CLIENT is overridden to DEVICE when everything is composable; this is
    // what keeps SwiftShader out of the normal path).
    bool all_device = !d->has_color_transform;
    std::string first_fail = d->has_color_transform ? "display color transform" : "";
    if (d->has_color_transform) {
        ++dev->fallback_counts["display color transform"];
    }
    for (Layer* l : ordered) {
        const bool is_solid = (l->composition == HWC2_COMPOSITION_SOLID_COLOR);
        const bool known_type =
            l->composition == HWC2_COMPOSITION_DEVICE ||
            l->composition == HWC2_COMPOSITION_CLIENT ||
            l->composition == HWC2_COMPOSITION_SOLID_COLOR ||
            l->composition == HWC2_COMPOSITION_CURSOR;
        const char* reason = nullptr;
        bool ok = false;
        if (!known_type) {
            reason = "unsupported composition type";
        } else {
            LayerPlan plan;
            ok = makeLayerPlan(*l, is_solid, W, H, &plan, &reason);
        }
        if (!ok) {
            all_device = false;
            const char* r = reason ? reason : "unknown";
            ++dev->fallback_counts[r];
            if (first_fail.empty()) {
                first_fail = "layer " + std::to_string(l->id) + ": " + r;
            }
        }
    }

    d->all_device = all_device;
    d->changed_types.clear();
    d->frame_types.clear();
    // Full-frame recomposition is sticky until presented, and triggered by
    // geometry/fingerprint changes, layer add/remove, or a DEVICE<->CLIENT
    // mode switch.
    bool state_changed = d->state_changed || d->force_full_frame;
    if (prev_all_device != all_device) state_changed = true;
    for (Layer* l : ordered) {
        const int32_t target =
            !all_device ? HWC2_COMPOSITION_CLIENT
                        : (l->composition == HWC2_COMPOSITION_SOLID_COLOR
                               ? HWC2_COMPOSITION_SOLID_COLOR
                               : HWC2_COMPOSITION_DEVICE);
        if (l->validated_composition != target) state_changed = true;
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
        if (d->client_fence >= 0) ::close(d->client_fence);
        d->client_target = nullptr;
        d->client_fence = -1;
        d->client_damage.clear();
    }

    *outNumTypes = static_cast<uint32_t>(d->changed_types.size());
    *outNumRequests = 0;

    const size_t changes = d->changed_types.size();
    const uint64_t now = nowMs();
    if (all_device) {
        if (d->last_logged_mode != 1 ||
            (changes > 0 && now - d->validate_log_ms >= 2000)) {
            LOGI("validate: %zu layer(s), mode=DEVICE, changes=%zu", ordered.size(), changes);
            d->validate_log_ms = now;
        }
    } else if (d->fallback_reason != first_fail || now - d->fallback_log_ms >= 2000) {
        LOGW("validate: %zu layer(s), mode=CLIENT (fallback: %s), changes=%zu", ordered.size(),
             first_fail.empty() ? "unknown" : first_fail.c_str(), changes);
        d->fallback_reason = first_fail.empty() ? "unknown" : first_fail;
        d->fallback_log_ms = now;
    }
    d->last_logged_mode = all_device ? 1 : 0;
    return changes == 0 ? HWC2_ERROR_NONE : HWC2_ERROR_HAS_CHANGES;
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
    if (!d) return HWC2_ERROR_BAD_DISPLAY;
    if (d->client_fence >= 0) ::close(d->client_fence);
    d->client_target = target;
    // Per HWC2, the caller retains ownership of acquireFence; dup it so we can
    // safely wait on and close our own fd in presentDisplay.
    d->client_fence = dupFence(acquireFence);
    d->client_damage.clear();
    for (uint32_t i = 0; i < damage.numRects && damage.rects; ++i)
        d->client_damage.push_back(damage.rects[i]);
    return HWC2_ERROR_NONE;
}

// ---------------------------------------------------------------------------
// Client-side WebGPU/WebGL2 UI layer export (System UI / Launcher)
// ---------------------------------------------------------------------------

void CloseLayerShm(HwcDevice* dev) {
    if (dev->layer_shm_base && dev->layer_shm_base != MAP_FAILED) {
        ::munmap(dev->layer_shm_base, dev->layer_shm_size);
    }
    dev->layer_shm_base = nullptr;
    dev->layer_ctrl = nullptr;
    dev->layer_shm_size = 0;
    if (dev->layer_shm_fd >= 0) {
        ::close(dev->layer_shm_fd);
        dev->layer_shm_fd = -1;
    }
}

bool OpenLayerShm(HwcDevice* dev, uint32_t w, uint32_t h) {
    const char* env_path = std::getenv("CLOUDPHONE_LAYER_SHM");
    const char* path = (env_path && *env_path) ? env_path : kLayerShmPath;
    const uint32_t slot_sz = cpcr::layerSlotSize(w, h);
    const uint64_t total_sz = cpcr::layerShmSize(w, h, cpcr::kMaxSlots);

    int fd = ::open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) {
        LOGW("OpenLayerShm(%s) failed: %s", path, std::strerror(errno));
        return false;
    }
    ::fchmod(fd, 0666);
    if (::ftruncate(fd, static_cast<off_t>(total_sz)) != 0) {
        LOGW("OpenLayerShm ftruncate(%llu) failed: %s",
             static_cast<unsigned long long>(total_sz), std::strerror(errno));
        ::close(fd);
        return false;
    }
    void* base = ::mmap(nullptr, static_cast<size_t>(total_sz), PROT_READ | PROT_WRITE,
                        MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        LOGW("OpenLayerShm mmap failed: %s", std::strerror(errno));
        ::close(fd);
        return false;
    }
    std::memset(base, 0, cpcr::kCtrlBytes);
    auto* ctrl = reinterpret_cast<cpcr::LayerShmControl*>(base);
    ctrl->version.store(cpcr::kLayShmVersion, std::memory_order_relaxed);
    ctrl->width.store(w, std::memory_order_relaxed);
    ctrl->height.store(h, std::memory_order_relaxed);
    ctrl->slot_size.store(slot_sz, std::memory_order_relaxed);
    ctrl->slot_count.store(cpcr::kMaxSlots, std::memory_order_relaxed);
    ctrl->compose_mode.store(1, std::memory_order_relaxed);
    ctrl->resync_request.store(1, std::memory_order_relaxed);
    ctrl->magic.store(cpcr::kLayShmMagic, std::memory_order_release);

    dev->layer_shm_fd = fd;
    dev->layer_shm_base = static_cast<uint8_t*>(base);
    dev->layer_shm_size = static_cast<size_t>(total_sz);
    dev->layer_ctrl = ctrl;
    dev->layer_slot_size = slot_sz;
    dev->layer_slot_count = cpcr::kMaxSlots;
    dev->layer_need_keyframe = true;
    LOGI("LayerShm ready: %s (%ux%u, %u slots x %u KB)", path, w, h, cpcr::kMaxSlots,
         slot_sz / 1024u);
    return true;
}

struct SlotWriter {
    uint8_t* base = nullptr;
    size_t cap = 0;
    size_t pos = 0;
    bool overflow = false;

    bool put(const void* src, size_t n) {
        if (overflow || pos + n > cap) {
            overflow = true;
            return false;
        }
        if (n > 0) std::memcpy(base + pos, src, n);
        pos += n;
        return true;
    }
};

bool writeRectPayload(HwcDevice* dev, SlotWriter& wr, const uint8_t* rgba, int stride_px,
                      int rx, int ry, int rw, int rh) {
    if (rw <= 0 || rh <= 0) return true;
    const size_t raw_bytes = static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u;
    if (dev->layer_pack_buf.size() < raw_bytes) dev->layer_pack_buf.resize(raw_bytes);
    const size_t row_bytes = static_cast<size_t>(rw) * 4u;
    for (int y = 0; y < rh; ++y) {
        const uint8_t* src_row = rgba + (static_cast<size_t>(ry + y) * stride_px + rx) * 4u;
        std::memcpy(dev->layer_pack_buf.data() + static_cast<size_t>(y) * row_bytes, src_row,
                    row_bytes);
    }

    const int bound = cpcr::lz4Bound(static_cast<int>(raw_bytes));
    if (static_cast<int>(dev->layer_lz4_buf.size()) < bound) {
        dev->layer_lz4_buf.resize(static_cast<size_t>(bound));
    }
    int csz = cpcr::lz4Compress(dev->layer_pack_buf.data(), static_cast<int>(raw_bytes),
                                dev->layer_lz4_buf.data(), static_cast<int>(dev->layer_lz4_buf.size()));
    const bool use_lz4 = (csz > 0 && static_cast<size_t>(csz) + 16 < raw_bytes);

    cpcr::RectContentHeader rhdr{};
    rhdr.x = rx;
    rhdr.y = ry;
    rhdr.w = static_cast<uint32_t>(rw);
    rhdr.h = static_cast<uint32_t>(rh);
    rhdr.raw_bytes = static_cast<uint32_t>(raw_bytes);
    rhdr.comp_bytes = use_lz4 ? static_cast<uint32_t>(csz) : static_cast<uint32_t>(raw_bytes);
    rhdr.codec = use_lz4 ? cpcr::kCodecLz4 : cpcr::kCodecRaw;
    if (!wr.put(&rhdr, sizeof(rhdr))) return false;
    return wr.put(use_lz4 ? dev->layer_lz4_buf.data() : dev->layer_pack_buf.data(),
                  rhdr.comp_bytes);
}

void presentLayers(HwcDevice* dev, Display* d, const std::vector<Layer*>& ordered, int W, int H,
                   bool full_frame) {
    cpcr::LayerShmControl* ctrl = dev->layer_ctrl;
    if (!ctrl || !dev->layer_shm_base) return;

    // Always consume resync_request unconditionally (no || short-circuit double keyframe)
    const bool resync = (ctrl->resync_request.exchange(0, std::memory_order_acq_rel) != 0);
    const bool keyframe = dev->layer_need_keyframe || resync;

    const uint64_t seq = dev->layer_seq + 1;
    const uint32_t slot_idx = static_cast<uint32_t>((seq - 1) % dev->layer_slot_count);
    uint8_t* slot_ptr = dev->layer_shm_base + cpcr::layerSlotOffset(slot_idx, dev->layer_slot_size);
    auto* shdr = reinterpret_cast<cpcr::LayerSlotHeader*>(slot_ptr);
    uint8_t* payload_ptr = slot_ptr + cpcr::kSlotHeaderBytes;
    const size_t payload_cap = dev->layer_slot_size - cpcr::kSlotHeaderBytes;

    SlotWriter wr{payload_ptr, payload_cap, 0, false};

    const bool use_device_layers = d->all_device && ordered.size() <= cpcr::kMaxLayers;

    cpcr::SceneHeader scene{};
    scene.magic = cpcr::kSceneMagic;
    scene.version = cpcr::kSceneVersion;
    scene.flags = keyframe ? cpcr::kSceneFlagKeyframe : 0;
    scene.width = static_cast<uint32_t>(W);
    scene.height = static_cast<uint32_t>(H);
    scene.layer_count = use_device_layers ? static_cast<uint32_t>(ordered.size()) : 1u;
    wr.put(&scene, sizeof(scene));

    if (use_device_layers) {
        // Symmetrically reset ct_exported when returning to DEVICE layers
        d->ct_exported = false;
        d->ct_export_w = 0;
        d->ct_export_h = 0;

        for (Layer* l : ordered) {
            const bool is_solid = (l->composition == HWC2_COMPOSITION_SOLID_COLOR);
            const char* reason = nullptr;
            LayerPlan p;
            makeLayerPlan(*l, is_solid, W, H, &p, &reason);
            cpcr::LayerEntryHeader eh{};
            eh.layer_id = static_cast<uint32_t>(l->id);
            eh.frame_l = p.frame_l;
            eh.frame_t = p.frame_t;
            eh.frame_w = p.frame_w;
            eh.frame_h = p.frame_h;
            eh.crop_l = p.crop_l;
            eh.crop_t = p.crop_t;
            eh.crop_r = p.crop_r;
            eh.crop_b = p.crop_b;
            eh.buf_w = static_cast<uint32_t>(p.buf_w);
            eh.buf_h = static_cast<uint32_t>(p.buf_h);
            eh.stride_px = static_cast<uint32_t>(p.stride_px);
            eh.transform = p.transform;
            eh.blend = p.blend;  // HWC2_BLEND_MODE_NONE(1) / PREMULTIPLIED(2) / COVERAGE(3)
            eh.plane_alpha = static_cast<uint32_t>(p.pa255);
            eh.color_rgba = static_cast<uint32_t>(p.cr) | (static_cast<uint32_t>(p.cg) << 8) |
                            (static_cast<uint32_t>(p.cb) << 16) |
                            (static_cast<uint32_t>(p.solid_alpha) << 24);

            if (!p.valid || p.invisible) {
                eh.flags |= cpcr::kLayerFlagInvisible;
                l->export_was_invisible = true;
                wr.put(&eh, sizeof(eh));
                continue;
            }
            if (p.opaque) eh.flags |= cpcr::kLayerFlagOpaque;
            if (p.solid) {
                eh.flags |= cpcr::kLayerFlagSolid;
                l->export_has_state = true;
                l->export_was_invisible = false;
                wr.put(&eh, sizeof(eh));
                continue;
            }

            const bool need_full = keyframe || !l->export_has_state || l->export_was_invisible ||
                                   l->export_w != p.buf_w || l->export_h != p.buf_h;
            if (need_full) eh.flags |= cpcr::kLayerFlagFull;

            // Record offset to patch content_count in-place after writing rects
            const size_t eh_off = wr.pos;
            wr.put(&eh, sizeof(eh));

            uint32_t written = 0;
            const bool content_changed = need_full || l->buffer_dirty || l->has_damage;
            if (content_changed && p.buf_w > 0 && p.buf_h > 0) {
                const size_t map_len = static_cast<size_t>(p.handle.size);
                void* mapped = ::mmap(nullptr, map_len, PROT_READ, MAP_SHARED, p.handle.fd, 0);
                if (mapped != MAP_FAILED) {
                    const uint8_t* rgba = static_cast<const uint8_t*>(mapped) + p.handle.offset;
                    if (need_full || !l->has_damage || l->damage.empty()) {
                        if (writeRectPayload(dev, wr, rgba, p.stride_px, 0, 0, p.buf_w, p.buf_h)) {
                            written = 1;
                        }
                    } else {
                        int x0 = p.buf_w, y0 = p.buf_h, x1 = 0, y1 = 0;
                        for (const auto& r : l->damage) {
                            if (r.right <= r.left || r.bottom <= r.top) continue;
                            x0 = std::min(x0, std::max(0, r.left));
                            y0 = std::min(y0, std::max(0, r.top));
                            x1 = std::max(x1, std::min(p.buf_w, r.right));
                            y1 = std::max(y1, std::min(p.buf_h, r.bottom));
                        }
                        if (x1 > x0 && y1 > y0) {
                            if (writeRectPayload(dev, wr, rgba, p.stride_px, x0, y0, x1 - x0,
                                                 y1 - y0)) {
                                written = 1;
                            }
                        }
                    }
                    ::munmap(mapped, map_len);
                }
            }

            if (!wr.overflow) {
                eh.content_count = written;
                std::memcpy(payload_ptr + eh_off, &eh, sizeof(eh));
            }
            l->export_has_state = true;
            l->export_was_invisible = false;
            l->export_w = p.buf_w;
            l->export_h = p.buf_h;
            l->buffer_dirty = false;
            l->has_damage = false;
            l->damage.clear();
        }
    } else {
        for (Layer* l : ordered) l->export_has_state = false;

        cpcr::LayerEntryHeader eh{};
        eh.layer_id = cpcr::kSyntheticTargetLayerId;
        eh.flags = cpcr::kLayerFlagClientTarget | cpcr::kLayerFlagOpaque;
        eh.frame_l = 0;
        eh.frame_t = 0;
        eh.frame_w = W;
        eh.frame_h = H;
        eh.crop_l = 0;
        eh.crop_t = 0;
        eh.crop_r = W;
        eh.crop_b = H;
        eh.buf_w = static_cast<uint32_t>(W);
        eh.buf_h = static_cast<uint32_t>(H);
        const int stride_px = (W + 1) & ~1;
        eh.stride_px = static_cast<uint32_t>(stride_px);
        eh.transform = 0;
        eh.blend = cpcr::kBlendNone;
        eh.plane_alpha = 255;

        const bool need_full = keyframe || full_frame || !d->ct_exported || d->ct_export_w != W ||
                               d->ct_export_h != H;
        if (need_full) eh.flags |= cpcr::kLayerFlagFull;

        const size_t eh_off = wr.pos;
        wr.put(&eh, sizeof(eh));

        uint32_t written = 0;
        HandleInfo hi;
        if (d->client_target && getHandleInfo(d->client_target, &hi)) {
            const uint64_t need =
                static_cast<uint64_t>((H + 1) & ~1) * static_cast<uint64_t>(stride_px) * 4ull;
            if (hi.offset >= 0 &&
                static_cast<uint64_t>(hi.offset) + need <= static_cast<uint64_t>(hi.size)) {
                void* mapped = ::mmap(nullptr, static_cast<size_t>(hi.size), PROT_READ, MAP_SHARED,
                                      hi.fd, 0);
                if (mapped != MAP_FAILED) {
                    const uint8_t* rgba = static_cast<const uint8_t*>(mapped) + hi.offset;
                    int bx = 0, by = 0, bw = W, bh = H;
                    bool has_rect = true;
                    if (!need_full && !d->client_damage.empty()) {
                        int x0 = W, y0 = H, x1 = 0, y1 = 0;
                        for (const auto& r : d->client_damage) {
                            if (r.right <= r.left || r.bottom <= r.top) continue;
                            x0 = std::min(x0, std::max(0, r.left));
                            y0 = std::min(y0, std::max(0, r.top));
                            x1 = std::max(x1, std::min(W, r.right));
                            y1 = std::max(y1, std::min(H, r.bottom));
                        }
                        if (x1 > x0 && y1 > y0) {
                            bx = x0; by = y0; bw = x1 - x0; bh = y1 - y0;
                        } else {
                            has_rect = false;
                        }
                    }
                    if (has_rect && writeRectPayload(dev, wr, rgba, stride_px, bx, by, bw, bh)) {
                        written = 1;
                    }
                    ::munmap(mapped, static_cast<size_t>(hi.size));
                }
            }
        }
        if (!wr.overflow) {
            eh.content_count = written;
            std::memcpy(payload_ptr + eh_off, &eh, sizeof(eh));
        }
        d->ct_exported = true;
        d->ct_export_w = W;
        d->ct_export_h = H;
    }

    if (wr.overflow) {
        ++dev->layer_overflow;
        ctrl->overflow_count.fetch_add(1, std::memory_order_relaxed);
        dev->layer_need_keyframe = true;
        LOGW("presentLayers: slot overflow (%zu > %zu), dropping frame", wr.pos, payload_cap);
        return;
    }

    shdr->payload_bytes = static_cast<uint32_t>(wr.pos);
    shdr->flags = scene.flags;
    shdr->width = scene.width;
    shdr->height = scene.height;
    shdr->layer_count = scene.layer_count;
    shdr->seq.store(seq, std::memory_order_release);

    dev->layer_seq = seq;
    ++dev->layer_frames;
    if (keyframe) {
        ++dev->layer_keyframes;
        ctrl->keyframe_seq.store(seq, std::memory_order_relaxed);
    }
    dev->layer_bytes += wr.pos;
    dev->layer_need_keyframe = false;

    ctrl->last_export_layers.store(scene.layer_count, std::memory_order_relaxed);
    ctrl->exported_bytes.store(dev->layer_bytes, std::memory_order_relaxed);
    ctrl->write_seq.store(seq, std::memory_order_release);

    dev->fastpath.Notify();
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
    const bool full_frame = d->state_changed || d->force_full_frame;
    d->state_changed = false;
    d->force_full_frame = false;

    // Pure WebGPU/WebGL2 UI layer export mode (zero I420 / software composition)
    const bool want_layers =
        dev->layer_ctrl && dev->layer_ctrl->compose_mode.load(std::memory_order_acquire) != 0;
    if (want_layers != dev->layer_mode_active) {
        dev->layer_mode_active = want_layers;
        if (want_layers) {
            dev->layer_need_keyframe = true;
            for (Layer* l : ordered) l->export_has_state = false;
            d->ct_exported = false;
        }
    }
    if (want_layers) {
        presentLayers(dev, d, ordered, W, H, full_frame);
        return HWC2_ERROR_NONE;
    }

    if (d->all_device) {
        ++dev->frames_device;
        presentDevice(dev, d, ordered, W, H, full_frame);
        return HWC2_ERROR_NONE;
    }

    // CLIENT fallback: SurfaceFlinger has composed all layers into the client
    // target buffer (RGBA8888, stride = align(W, 2)).  Convert it directly.
    ++dev->frames_client;
    if (!d->client_target) {
        d->force_full_frame = true;
        d->state_changed = true;
        return HWC2_ERROR_NONE;
    }
    HandleInfo hi;
    if (!getHandleInfo(d->client_target, &hi)) {
        LOGE("present: invalid client target handle");
        d->force_full_frame = true;
        d->state_changed = true;
        return HWC2_ERROR_NONE;
    }
    const int stride_px = (W + 1) & ~1;
    const uint64_t need = static_cast<uint64_t>((H + 1) & ~1) * static_cast<uint64_t>(stride_px) * 4ull;
    if (hi.offset < 0 || static_cast<uint64_t>(hi.offset) + need > static_cast<uint64_t>(hi.size)) {
        LOGE("present: client target too small (offset=%d size=%d need=%llu)", hi.offset, hi.size,
             static_cast<unsigned long long>(need));
        d->force_full_frame = true;
        d->state_changed = true;
        return HWC2_ERROR_NONE;
    }
    int bx = 0, by = 0, bw = W, bh = H;
    if (!full_frame && !d->client_damage.empty()) {
        // Same semantics as setLayerSurfaceDamage: an empty vector above means
        // numRects == 0 (whole buffer damaged); with at least one rect, empty
        // rects mean no change, and a list of only empty rects means no damage.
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
        if (!any || x1 <= x0 || y1 <= y0) return HWC2_ERROR_NONE;
        // ConvertRect() rounds the rectangle out to even coordinates; do the
        // same for the composition box and the published damage metadata.
        x0 &= ~1;
        y0 &= ~1;
        x1 = std::min(W, (x1 + 1) & ~1);
        y1 = std::min(H, (y1 + 1) & ~1);
        if (x1 <= x0 || y1 <= y0) return HWC2_ERROR_NONE;
        bx = x0;
        by = y0;
        bw = x1 - x0;
        bh = y1 - y0;
    }
    void* map = ::mmap(nullptr, static_cast<size_t>(hi.size), PROT_READ, MAP_SHARED, hi.fd, 0);
    if (map == MAP_FAILED) {
        LOGE("present: mmap client target failed: %s", std::strerror(errno));
        d->force_full_frame = true;
        d->state_changed = true;
        return HWC2_ERROR_NONE;
    }
    const uint8_t* base = static_cast<const uint8_t*>(map) + hi.offset;
    if (dev->fastpath.ConvertRect(base, stride_px * 4, bx, by, bw, bh)) {
        dev->fastpath.Commit(bx, by, bw, bh);
        ++dev->seq_published;
        if (bx == 0 && by == 0 && bw == W && bh == H) ++dev->frames_full_convert;
        else ++dev->frames_dirty_convert;
    } else if (full_frame) {
        d->force_full_frame = true;
        d->state_changed = true;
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
        return getDisplay(dev, display) ? HWC2_ERROR_BAD_LAYER : HWC2_ERROR_BAD_DISPLAY;
    }
    if (l->acquire_fence >= 0) ::close(l->acquire_fence);
    // Per HWC2, the caller retains ownership of acquireFence.
    l->acquire_fence = dupFence(acquireFence);
    // A new buffer with the same geometry is a normal content update: it does
    // not force full-frame damage (setLayerSurfaceDamage drives that).  We do
    // keep the handle even for CLIENT-requested layers because validateDisplay
    // may promote them to DEVICE when everything is CPU-composable.
    l->buffer = buffer;
    l->buffer_dirty = true;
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
    // Per HWC2, setLayerColor only has an effect while the layer's requested
    // composition type is SOLID_COLOR.
    if (l->composition == HWC2_COMPOSITION_SOLID_COLOR) {
        l->color = color;
        l->has_color = true;
    }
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
    // Per HWC2, the caller retains ownership of releaseFence.
    (void)releaseFence;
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
    std::string out;
    {
        std::lock_guard<std::mutex> lk(dev->mutex);
        const Display& d = dev->display;
        char line[512];
        std::snprintf(line, sizeof(line),
                      "Redroid Ultra HWC\n"
                      "  display: %ux%u @ %u.%03u Hz, dpi %u\n"
                      "  layers: %zu\n",
                      d.width, d.height, 1000000000u / std::max(1u, d.vsync_period_ns),
                      static_cast<unsigned>((1000000000000ull /
                                             std::max(1u, d.vsync_period_ns)) %
                                            1000),
                      d.dpi_x, d.layers.size());
        out += line;
        std::snprintf(line, sizeof(line),
                      "  frames: presented=%llu device=%llu client=%llu full=%llu dirty=%llu "
                      "seq=%llu\n",
                      static_cast<unsigned long long>(dev->frames_presented),
                      static_cast<unsigned long long>(dev->frames_device),
                      static_cast<unsigned long long>(dev->frames_client),
                      static_cast<unsigned long long>(dev->frames_full_convert),
                      static_cast<unsigned long long>(dev->frames_dirty_convert),
                      static_cast<unsigned long long>(dev->seq_published));
        out += line;
        std::snprintf(line, sizeof(line),
                      "  features: solid=%llu scaled=%llu transformed=%llu blended=%llu\n",
                      static_cast<unsigned long long>(dev->frames_solid),
                      static_cast<unsigned long long>(dev->frames_scaled),
                      static_cast<unsigned long long>(dev->frames_transformed),
                      static_cast<unsigned long long>(dev->frames_blended));
        out += line;
        std::snprintf(line, sizeof(line), "  last_fallback: %s\n",
                      d.fallback_reason.empty() ? "none" : d.fallback_reason.c_str());
        out += line;
        if (!dev->fallback_counts.empty()) {
            std::string reasons = "  fallback_reasons:";
            for (const auto& kv : dev->fallback_counts) {
                reasons += " " + kv.first + "=" + std::to_string(kv.second) + ";";
            }
            reasons += "\n";
            out += reasons;
        }
        std::snprintf(line, sizeof(line), "  shm: %s (valid=%d, seq=%llu)\n", kShmPath,
                      dev->fastpath.valid() ? 1 : 0,
                      static_cast<unsigned long long>(dev->fastpath.seq()));
        out += line;
        std::snprintf(line, sizeof(line),
                      "  client_layers: mode=%s active=%d frames=%llu keyframes=%llu bytes=%llu "
                      "overflow=%llu seq=%llu\n",
                      dev->layer_ctrl ? "available" : "disabled",
                      dev->layer_mode_active ? 1 : 0,
                      static_cast<unsigned long long>(dev->layer_frames),
                      static_cast<unsigned long long>(dev->layer_keyframes),
                      static_cast<unsigned long long>(dev->layer_bytes),
                      static_cast<unsigned long long>(dev->layer_overflow),
                      static_cast<unsigned long long>(dev->layer_seq));
        out += line;
    }
    const uint32_t len = static_cast<uint32_t>(out.size());
    if (!outBuffer) {
        *outSize = len;
        return;
    }
    const uint32_t copy = std::min(*outSize, len);
    std::memcpy(outBuffer, out.data(), copy);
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
        CloseLayerShm(dev);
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
    if (!OpenLayerShm(dev, d.width, d.height)) {
        LOGW("LayerShm unavailable; client UI layer stream disabled");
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
