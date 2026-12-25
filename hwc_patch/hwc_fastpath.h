// hwc_fastpath.h
// -----------------------------------------------------------------------------
// cloudphone-ultra: dirty-rectangle RGBA8888 -> I420 conversion, shared-memory
// frame publication and zero-polling Unix datagram wake-up for the native agent.
//
// This header is self-contained (no libyuv / no AOSP dependency) and provides an
// ARM64 NEON fast path plus a portable scalar fallback.  It is shared verbatim
// by the custom HWC module (hwcomposer_redroid.cpp) and the unit test.
//
// Wire format of the shared memory file (must match cloudphone_agent.cpp):
//   [ ShmFrameHeader (64 bytes, alignas(64)) ][ Y plane W*H ][ U plane W*H/4 ][ V plane W*H/4 ]
// The header's `seq` is an acquire/release counter: the HWC bumps it after the
// YUV data for a frame has been written, then sends one byte on the Unix
// datagram socket.  The agent blocks in poll() on that socket, so a static
// screen costs exactly 0 % CPU on both sides.
// -----------------------------------------------------------------------------
#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define HWC_FASTPATH_NEON 1
#else
#define HWC_FASTPATH_NEON 0
#endif

namespace hwcfast {

// 64-byte aligned so the Y plane starts on a cache line and the whole header
// never shares a cache line with pixel data written by the HWC.
struct alignas(64) ShmFrameHeader {
    std::atomic<uint64_t> seq;  // bumped once per published frame
    uint32_t width;             // even, Y plane width in pixels
    uint32_t height;            // even, Y plane height in pixels
    uint32_t yuv_size;          // width * height * 3 / 2
    uint32_t damage_x;          // bounding box of the rects converted this commit
    uint32_t damage_y;
    uint32_t damage_w;
    uint32_t damage_h;
    uint32_t pad0;              // keep 8-byte alignment for write_seq
    std::atomic<uint64_t> write_seq;  // seqlock: odd while HWC writes YUV, even when stable
};
static_assert(sizeof(ShmFrameHeader) == 64, "ShmFrameHeader must stay 64 bytes");

inline uint8_t clamp_u8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// BT.601 limited range (the same matrix libyuv::ABGRToI420 uses by default).
//   Y = 16 + (66 R + 129 G + 25 B + 128) >> 8
//   U = 128 + ((-38 R - 74 G + 112 B) >> 8)      (averaged over each 2x2 block)
//   V = 128 + ((112 R - 94 G - 18 B) >> 8)       (averaged over each 2x2 block)
// `rgba` points at the top-left of the FULL frame; `rx, ry, rw, rh` must be
// even-aligned and inside [0,width) x [0,height).
inline void RGBA8888ToI420Rect(const uint8_t* rgba, int rgba_stride,
                               uint8_t* y_plane, int y_stride,
                               uint8_t* u_plane, uint8_t* v_plane, int uv_stride,
                               int rx, int ry, int rw, int rh) {
    const uint8_t* src = rgba + static_cast<size_t>(ry) * rgba_stride +
                         static_cast<size_t>(rx) * 4;
    uint8_t* dst_y = y_plane + static_cast<size_t>(ry) * y_stride + rx;
    uint8_t* dst_u = u_plane + static_cast<size_t>(ry / 2) * uv_stride + rx / 2;
    uint8_t* dst_v = v_plane + static_cast<size_t>(ry / 2) * uv_stride + rx / 2;

    for (int j = 0; j < rh; j += 2) {
        const uint8_t* r0 = src + static_cast<size_t>(j) * rgba_stride;
        const uint8_t* r1 = r0 + rgba_stride;
        uint8_t* y0 = dst_y + static_cast<size_t>(j) * y_stride;
        uint8_t* y1 = y0 + y_stride;
        uint8_t* du = dst_u + static_cast<size_t>(j / 2) * uv_stride;
        uint8_t* dv = dst_v + static_cast<size_t>(j / 2) * uv_stride;

        int i = 0;
#if HWC_FASTPATH_NEON
        for (; i + 16 <= rw; i += 16) {
            uint8x16x4_t a = vld4q_u8(r0 + static_cast<size_t>(i) * 4);
            uint8x16x4_t b = vld4q_u8(r1 + static_cast<size_t>(i) * 4);

            // Luma for both rows (16 pixels each).
            const uint16x8_t bias = vdupq_n_u16(4096 + 128);
            const uint8x8_t kR = vdup_n_u8(66);
            const uint8x8_t kG = vdup_n_u8(129);
            const uint8x8_t kB = vdup_n_u8(25);
            auto luma8 = [&](uint8x8_t r, uint8x8_t g, uint8x8_t b) -> uint8x8_t {
                uint16x8_t acc = vaddq_u16(vmull_u8(r, kR), vmull_u8(g, kG));
                acc = vaddq_u16(acc, vmull_u8(b, kB));
                acc = vaddq_u16(acc, bias);
                return vshrn_n_u16(acc, 8);
            };
            vst1q_u8(y0 + i, vcombine_u8(luma8(vget_low_u8(a.val[0]), vget_low_u8(a.val[1]),
                                              vget_low_u8(a.val[2])),
                                         luma8(vget_high_u8(a.val[0]), vget_high_u8(a.val[1]),
                                               vget_high_u8(a.val[2]))));
            vst1q_u8(y1 + i, vcombine_u8(luma8(vget_low_u8(b.val[0]), vget_low_u8(b.val[1]),
                                              vget_low_u8(b.val[2])),
                                         luma8(vget_high_u8(b.val[0]), vget_high_u8(b.val[1]),
                                               vget_high_u8(b.val[2]))));

            // Chroma: sum the 2x2 blocks.  vaddl_u8 gives per-column sums of
            // both rows (8 columns per half); vpaddl_u16 adds column pairs, so
            // each lane is the sum of a 2x2 block's R, G or B values.
            uint32x4_t r4l = vpaddlq_u16(vaddl_u8(vget_low_u8(a.val[0]), vget_low_u8(b.val[0])));
            uint32x4_t r4h = vpaddlq_u16(vaddl_u8(vget_high_u8(a.val[0]), vget_high_u8(b.val[0])));
            uint32x4_t g4l = vpaddlq_u16(vaddl_u8(vget_low_u8(a.val[1]), vget_low_u8(b.val[1])));
            uint32x4_t g4h = vpaddlq_u16(vaddl_u8(vget_high_u8(a.val[1]), vget_high_u8(b.val[1])));
            uint32x4_t b4l = vpaddlq_u16(vaddl_u8(vget_low_u8(a.val[2]), vget_low_u8(b.val[2])));
            uint32x4_t b4h = vpaddlq_u16(vaddl_u8(vget_high_u8(a.val[2]), vget_high_u8(b.val[2])));

            auto calc = [&](uint32x4_t r, uint32x4_t g, uint32x4_t b, int cr, int cg, int cb) {
                int32x4_t acc = vmulq_n_s32(vreinterpretq_s32_u32(r), cr);
                acc = vaddq_s32(acc, vmulq_n_s32(vreinterpretq_s32_u32(g), cg));
                acc = vaddq_s32(acc, vmulq_n_s32(vreinterpretq_s32_u32(b), cb));
                acc = vaddq_s32(acc, vdupq_n_s32(512));
                acc = vshrq_n_s32(acc, 10);
                return vaddq_s32(acc, vdupq_n_s32(128));
            };
            int16x8_t u16 = vcombine_s16(vmovn_s32(calc(r4l, g4l, b4l, -38, -74, 112)),
                                         vmovn_s32(calc(r4h, g4h, b4h, -38, -74, 112)));
            int16x8_t v16 = vcombine_s16(vmovn_s32(calc(r4l, g4l, b4l, 112, -94, -18)),
                                         vmovn_s32(calc(r4h, g4h, b4h, 112, -94, -18)));
            vst1_u8(du + i / 2, vqmovn_u16(vreinterpretq_u16_s16(u16)));
            vst1_u8(dv + i / 2, vqmovn_u16(vreinterpretq_u16_s16(v16)));
        }
#endif
        // Scalar tail (also the whole loop on non-NEON builds).
        for (; i + 2 <= rw; i += 2) {
            const uint8_t* p00 = r0 + static_cast<size_t>(i) * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = r1 + static_cast<size_t>(i) * 4;
            const uint8_t* p11 = p10 + 4;

            auto luma = [](const uint8_t* p) -> uint8_t {
                return clamp_u8(16 + ((66 * p[0] + 129 * p[1] + 25 * p[2] + 128) >> 8));
            };
            y0[i] = luma(p00);
            y0[i + 1] = luma(p01);
            y1[i] = luma(p10);
            y1[i + 1] = luma(p11);

            int rs = p00[0] + p01[0] + p10[0] + p11[0];
            int gs = p00[1] + p01[1] + p10[1] + p11[1];
            int bs = p00[2] + p01[2] + p10[2] + p11[2];
            du[i / 2] = clamp_u8(128 + ((-38 * rs - 74 * gs + 112 * bs + 512) >> 10));
            dv[i / 2] = clamp_u8(128 + ((112 * rs - 94 * gs - 18 * bs + 512) >> 10));
        }
    }
}

// HwcFastPath owns the shared memory mapping and the notify socket used by the
// HWC module.  Single-threaded use (the HWC's presentDisplay path).
class HwcFastPath {
public:
    HwcFastPath() = default;
    ~HwcFastPath() { Shutdown(); }
    HwcFastPath(const HwcFastPath&) = delete;
    HwcFastPath& operator=(const HwcFastPath&) = delete;

    bool Init(const char* shm_path, const char* notify_sock_path, uint32_t w, uint32_t h) {
        Shutdown();
        width_ = w & ~1u;
        height_ = h & ~1u;
        if (width_ < 2 || height_ < 2) return false;
        yuv_size_ = width_ * height_ * 3 / 2;
        total_size_ = sizeof(ShmFrameHeader) + yuv_size_;

        shm_fd_ = ::open(shm_path, O_CREAT | O_RDWR | O_CLOEXEC, 0666);
        if (shm_fd_ < 0) return false;
        (void)::fchmod(shm_fd_, 0666);
        if (::ftruncate(shm_fd_, static_cast<off_t>(total_size_)) != 0) {
            Shutdown();
            return false;
        }
        void* ptr = ::mmap(nullptr, total_size_, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd_, 0);
        if (ptr == MAP_FAILED) {
            Shutdown();
            return false;
        }
        hdr_ = reinterpret_cast<ShmFrameHeader*>(ptr);
        yuv_buf_ = reinterpret_cast<uint8_t*>(ptr) + sizeof(ShmFrameHeader);
        // Neutral black in BT.601 limited range: Y=16, U=V=128.
        std::memset(yuv_buf_, 16, static_cast<size_t>(width_) * height_);
        std::memset(yuv_buf_ + static_cast<size_t>(width_) * height_, 128,
                    static_cast<size_t>(width_) * height_ / 2);
        hdr_->width = width_;
        hdr_->height = height_;
        hdr_->yuv_size = yuv_size_;
        hdr_->damage_x = hdr_->damage_y = hdr_->damage_w = hdr_->damage_h = 0;
        hdr_->pad0 = 0;
        hdr_->write_seq.store(0, std::memory_order_relaxed);
        hdr_->seq.store(0, std::memory_order_release);
        in_write_ = false;

        // Non-blocking Unix domain datagram socket: the HWC never blocks on a
        // slow/absent agent (sendto is simply dropped when nobody is bound).
#if defined(__linux__)
        sock_fd_ = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
        sock_fd_ = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        if (sock_fd_ >= 0) {
            ::fcntl(sock_fd_, F_SETFL, ::fcntl(sock_fd_, F_GETFL, 0) | O_NONBLOCK);
            ::fcntl(sock_fd_, F_SETFD, ::fcntl(sock_fd_, F_GETFD, 0) | FD_CLOEXEC);
        }
#endif
        std::memset(&peer_addr_, 0, sizeof(peer_addr_));
        peer_addr_.sun_family = AF_UNIX;
        if (notify_sock_path) {
            std::strncpy(peer_addr_.sun_path, notify_sock_path, sizeof(peer_addr_.sun_path) - 1);
        }
        return true;
    }

    void Shutdown() {
        if (hdr_) {
            ::munmap(hdr_, total_size_);
            hdr_ = nullptr;
        }
        yuv_buf_ = nullptr;
        if (shm_fd_ >= 0) {
            ::close(shm_fd_);
            shm_fd_ = -1;
        }
        if (sock_fd_ >= 0) {
            ::close(sock_fd_);
            sock_fd_ = -1;
        }
    }

    bool valid() const { return hdr_ != nullptr; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint64_t seq() const {
        return hdr_ ? hdr_->seq.load(std::memory_order_acquire) : 0;
    }

    // Convert an even-aligned rectangle of `rgba` (full frame, `stride_bytes`
    // bytes per row) into the shared-memory YUV planes without publishing it.
    // Call Commit() once after one or more rects have been converted.
    bool ConvertRect(const uint8_t* rgba, int stride_bytes, int rx, int ry, int rw, int rh) {
        if (!hdr_ || !rgba) return false;
        int x0 = std::max(0, rx) & ~1;
        int y0 = std::max(0, ry) & ~1;
        int x1 = std::min<int>(static_cast<int>(width_), (rx + rw + 1) & ~1);
        int y1 = std::min<int>(static_cast<int>(height_), (ry + rh + 1) & ~1);
        int cw = x1 - x0;
        int ch = y1 - y0;
        if (cw <= 0 || ch <= 0) return false;

        if (!in_write_) {
            const uint64_t cur = hdr_->write_seq.load(std::memory_order_relaxed);
            hdr_->write_seq.store((cur & ~1ull) + 1ull, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_acq_rel);
            in_write_ = true;
        }

        uint8_t* y_plane = yuv_buf_;
        uint8_t* u_plane = y_plane + static_cast<size_t>(width_) * height_;
        uint8_t* v_plane = u_plane + static_cast<size_t>(width_) * height_ / 4;
        RGBA8888ToI420Rect(rgba, stride_bytes, y_plane, static_cast<int>(width_), u_plane,
                           v_plane, static_cast<int>(width_ / 2), x0, y0, cw, ch);
        return true;
    }

    // Publish the data written by ConvertRect(): update the damage bounding
    // box, close the seqlock write section, bump seq (release), then wake agent.
    void Commit(int x, int y, int w, int h, bool notify = true) {
        if (!hdr_) return;
        hdr_->damage_x = static_cast<uint32_t>(std::max(0, x));
        hdr_->damage_y = static_cast<uint32_t>(std::max(0, y));
        hdr_->damage_w = static_cast<uint32_t>(std::max(0, w));
        hdr_->damage_h = static_cast<uint32_t>(std::max(0, h));
        if (in_write_) {
            const uint64_t cur = hdr_->write_seq.load(std::memory_order_relaxed);
            hdr_->write_seq.store((cur | 1ull) + 1ull, std::memory_order_release);
            in_write_ = false;
        }
        hdr_->seq.fetch_add(1, std::memory_order_release);
        if (notify) Notify();
    }

    void Notify() {
        if (sock_fd_ < 0) return;
        uint8_t ping = 1;
        (void)::sendto(sock_fd_, &ping, 1, MSG_DONTWAIT,
                       reinterpret_cast<const sockaddr*>(&peer_addr_), sizeof(peer_addr_));
    }

    // Guide-compatible convenience API: convert one rect, publish it and wake
    // the agent in a single call.  presentDisplay() uses ConvertRect + Commit
    // so several damage rects result in one seq bump / one wake-up.
    void WriteDamageRGBA(const uint8_t* rgba, int stride_bytes, int rx, int ry, int rw, int rh) {
        if (!hdr_ || !rgba || rw <= 0 || rh <= 0) return;
        int x0 = std::max(0, rx) & ~1;
        int y0 = std::max(0, ry) & ~1;
        int x1 = std::min<int>(static_cast<int>(width_), (rx + rw + 1) & ~1);
        int y1 = std::min<int>(static_cast<int>(height_), (ry + rh + 1) & ~1);
        if (x1 <= x0 || y1 <= y0) return;
        if (!ConvertRect(rgba, stride_bytes, x0, y0, x1 - x0, y1 - y0)) return;
        Commit(x0, y0, x1 - x0, y1 - y0);
    }

private:
    int shm_fd_ = -1;
    int sock_fd_ = -1;
    sockaddr_un peer_addr_{};
    uint32_t width_ = 0, height_ = 0, yuv_size_ = 0;
    size_t total_size_ = 0;
    ShmFrameHeader* hdr_ = nullptr;
    uint8_t* yuv_buf_ = nullptr;
    bool in_write_ = false;
};

}  // namespace hwcfast

// Keep the original un-namespaced names available for code written against the
// guide's reference header.
using hwcfast::HwcFastPath;
using hwcfast::ShmFrameHeader;
