// client_render_protocol.h
// -----------------------------------------------------------------------------
// cloudphone-ultra: client-side HWC UI layer stream protocol (WebGPU / WebGL2).
//
// In pure WebGPU/WebGL2 mode, HWC exports System UI / Launcher layers (dirty
// rects + LZ4 blocks) to shared memory so the browser renders them natively on
// GPU without x264 encoding or CPU software composition.
// -----------------------------------------------------------------------------
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cpcr {

constexpr uint32_t kLayShmMagic = 0x594C5043u;  // "CPLY"
constexpr uint32_t kLayShmVersion = 1;
constexpr uint32_t kCtrlBytes = 4096;
constexpr uint32_t kSlotHeaderBytes = 64;
constexpr uint32_t kMaxSlots = 4;
constexpr uint32_t kMaxLayers = 64;
constexpr uint32_t kChunkMaxPayload = 32 * 1024;
constexpr uint32_t kSyntheticTargetLayerId = 0xFFFFFFFFu;

constexpr uint32_t kSceneMagic = 0x4E454353u;  // "SCEN"
constexpr uint16_t kSceneVersion = 1;

// SceneHeader flags
constexpr uint16_t kSceneFlagKeyframe = 1u << 0;

// LayerEntryHeader flags
constexpr uint32_t kLayerFlagSolid = 1u << 0;
constexpr uint32_t kLayerFlagInvisible = 1u << 1;
constexpr uint32_t kLayerFlagOpaque = 1u << 2;
constexpr uint32_t kLayerFlagFull = 1u << 3;
constexpr uint32_t kLayerFlagClientTarget = 1u << 4;

// HWC2 blend modes (matches hardware/hwcomposer2.h HWC2_BLEND_MODE_*)
constexpr int32_t kBlendInvalid = 0;
constexpr int32_t kBlendNone = 1;
constexpr int32_t kBlendPremultiplied = 2;
constexpr int32_t kBlendCoverage = 3;

// Rect content codecs
constexpr uint32_t kCodecRaw = 0;
constexpr uint32_t kCodecLz4 = 1;

// DataChannel chunk framing (agent -> browser): 8-byte header + payload.
constexpr uint8_t kDcMsgFrameChunk = 1;
constexpr uint8_t kDcFlagFirst = 1u << 0;
constexpr uint8_t kDcFlagLast = 1u << 1;

#pragma pack(push, 1)
struct DcChunkHeader {
    uint8_t type;
    uint8_t flags;
    uint16_t reserved;
    uint32_t frame_seq;
};
static_assert(sizeof(DcChunkHeader) == 8, "DcChunkHeader size");

struct SceneHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t layer_count;
    uint32_t reserved;
    uint64_t reserved2;
};
static_assert(sizeof(SceneHeader) == 32, "SceneHeader size");

struct LayerEntryHeader {
    uint32_t layer_id;
    uint32_t flags;
    int32_t frame_l, frame_t, frame_w, frame_h;
    int32_t crop_l, crop_t, crop_r, crop_b;
    uint32_t buf_w, buf_h, stride_px;
    int32_t transform;
    int32_t blend;  // kBlendNone(1) / kBlendPremultiplied(2) / kBlendCoverage(3)
    uint32_t plane_alpha;  // 0..255
    uint32_t color_rgba;   // R | G<<8 | B<<16 | A<<24
    uint32_t content_count;
    uint32_t reserved[2];
};
static_assert(sizeof(LayerEntryHeader) == 80, "LayerEntryHeader size");

struct RectContentHeader {
    int32_t x, y;
    uint32_t w, h;
    uint32_t raw_bytes;   // w * h * 4
    uint32_t comp_bytes;  // payload bytes following this header
    uint32_t codec;       // kCodecRaw or kCodecLz4
    uint32_t reserved;
};
static_assert(sizeof(RectContentHeader) == 32, "RectContentHeader size");
#pragma pack(pop)

struct alignas(64) LayerShmControl {
    std::atomic<uint32_t> magic;
    std::atomic<uint32_t> version;
    std::atomic<uint32_t> width;
    std::atomic<uint32_t> height;
    std::atomic<uint32_t> slot_size;
    std::atomic<uint32_t> slot_count;
    std::atomic<uint32_t> compose_mode;     // 0 = idle/legacy, 1 = client layer streaming
    std::atomic<uint32_t> resync_request;   // 1 = emit full keyframe on next present
    std::atomic<uint32_t> overflow_count;
    std::atomic<uint32_t> last_export_layers;
    std::atomic<uint64_t> write_seq;
    std::atomic<uint64_t> keyframe_seq;
    std::atomic<uint64_t> exported_bytes;
    uint8_t reserved[64];
};
static_assert(sizeof(LayerShmControl) == 128, "LayerShmControl size");

struct alignas(64) LayerSlotHeader {
    std::atomic<uint64_t> seq;
    uint32_t payload_bytes;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t layer_count;
    uint32_t reserved;
};
static_assert(sizeof(LayerSlotHeader) == 64, "LayerSlotHeader size");

inline uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

constexpr uint64_t kSlotOverheadBytes = 256ull * 1024ull;
constexpr uint64_t kSlotFullScreenLayers = 4ull;

inline uint32_t layerSlotSize(uint32_t w, uint32_t h) {
    const uint64_t raw = static_cast<uint64_t>(w) * h * 4ull;
    return static_cast<uint32_t>(
        alignUp(kSlotOverheadBytes + raw * kSlotFullScreenLayers, 64ull));
}

inline uint64_t layerShmSize(uint32_t w, uint32_t h, uint32_t slots = kMaxSlots) {
    return static_cast<uint64_t>(kCtrlBytes) + static_cast<uint64_t>(slots) * layerSlotSize(w, h);
}

inline size_t layerSlotOffset(uint32_t slot_index, uint32_t slot_size) {
    return static_cast<size_t>(kCtrlBytes) + static_cast<size_t>(slot_index) * slot_size;
}

inline int lz4Bound(int src_size) { return src_size + (src_size / 255) + 16; }

inline int lz4Compress(const uint8_t* src, int src_size, uint8_t* dst, int dst_capacity) {
    if (!src || !dst || src_size < 0 || dst_capacity <= 0) return 0;
    if (src_size == 0) return 0;
    constexpr int kHashLog = 12;
    constexpr int kHashSize = 1 << kHashLog;
    int32_t hash_table[kHashSize];
    std::memset(hash_table, -1, sizeof(hash_table));

    auto load32 = [](const uint8_t* p) -> uint32_t {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    };
    auto hash4 = [&](const uint8_t* p) -> uint32_t {
        return (load32(p) * 2654435761u) >> (32 - kHashLog);
    };

    const uint8_t* ip = src;
    const uint8_t* const iend = src + src_size;
    const uint8_t* const mflimit = (src_size >= 12) ? (iend - 12) : src;
    const uint8_t* const matchlimit = (src_size >= 5) ? (iend - 5) : src;
    const uint8_t* anchor = src;

    uint8_t* op = dst;
    uint8_t* const oend = dst + dst_capacity;

    auto emitLastLiterals = [&](int lit_len) -> int {
        const int extra = lit_len >= 15 ? ((lit_len - 15) / 255 + 1) : 0;
        if (op + 1 + extra + lit_len > oend) return 0;
        if (lit_len >= 15) {
            *op++ = 0xF0u;
            int rem = lit_len - 15;
            while (rem >= 255) { *op++ = 255; rem -= 255; }
            *op++ = static_cast<uint8_t>(rem);
        } else {
            *op++ = static_cast<uint8_t>(lit_len << 4);
        }
        if (lit_len > 0) {
            std::memcpy(op, anchor, static_cast<size_t>(lit_len));
            op += lit_len;
        }
        return static_cast<int>(op - dst);
    };

    if (src_size < 13) return emitLastLiterals(src_size);
    hash_table[hash4(ip)] = 0;
    ++ip;

    while (ip < mflimit) {
        const uint8_t* ref = nullptr;
        int step = 1;
        int search_miss = 1 << 6;
        while (ip < mflimit) {
            const uint32_t h = hash4(ip);
            const int32_t ref_off = hash_table[h];
            hash_table[h] = static_cast<int32_t>(ip - src);
            if (ref_off >= 0) {
                const ptrdiff_t delta = (ip - src) - ref_off;
                if (delta > 0 && delta <= 65535 && load32(src + ref_off) == load32(ip)) {
                    ref = src + ref_off;
                    break;
                }
            }
            ip += step;
            step = (search_miss++ >> 6);
        }
        if (!ref) break;

        while (ip > anchor && ref > src && ip[-1] == ref[-1]) {
            --ip;
            --ref;
        }

        const int lit_len = static_cast<int>(ip - anchor);
        const uint32_t offset = static_cast<uint32_t>(ip - ref);
        ip += 4;
        ref += 4;
        while (ip < matchlimit && *ip == *ref) {
            ++ip;
            ++ref;
        }
        const int match_len = static_cast<int>((ip - ref) ? (ip - (anchor + lit_len) - 4) : 0);

        const int lit_extra = lit_len >= 15 ? ((lit_len - 15) / 255 + 1) : 0;
        const int mat_extra = match_len >= 15 ? ((match_len - 15) / 255 + 1) : 0;
        if (op + 1 + lit_extra + lit_len + 2 + mat_extra > oend) return 0;

        uint8_t* const token = op++;
        if (lit_len >= 15) {
            *token = 0xF0u;
            int rem = lit_len - 15;
            while (rem >= 255) { *op++ = 255; rem -= 255; }
            *op++ = static_cast<uint8_t>(rem);
        } else {
            *token = static_cast<uint8_t>(lit_len << 4);
        }
        if (lit_len > 0) {
            std::memcpy(op, anchor, static_cast<size_t>(lit_len));
            op += lit_len;
        }
        *op++ = static_cast<uint8_t>(offset & 0xFFu);
        *op++ = static_cast<uint8_t>((offset >> 8) & 0xFFu);
        if (match_len >= 15) {
            *token |= 0x0Fu;
            int rem = match_len - 15;
            while (rem >= 255) { *op++ = 255; rem -= 255; }
            *op++ = static_cast<uint8_t>(rem);
        } else {
            *token |= static_cast<uint8_t>(match_len);
        }
        anchor = ip;
        if (ip >= mflimit) break;
        if (ip - 2 >= src) hash_table[hash4(ip - 2)] = static_cast<int32_t>((ip - 2) - src);
    }

    return emitLastLiterals(static_cast<int>(iend - anchor));
}

inline int lz4Decompress(const uint8_t* src, int src_size, uint8_t* dst, int dst_capacity) {
    if (!src || !dst || src_size < 0 || dst_capacity < 0) return -1;
    const uint8_t* ip = src;
    const uint8_t* const iend = src + src_size;
    uint8_t* op = dst;
    uint8_t* const oend = dst + dst_capacity;
    while (ip < iend) {
        const uint8_t token = *ip++;
        int lit_len = token >> 4;
        if (lit_len == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                lit_len += s;
                if (lit_len > dst_capacity) return -1;
            } while (s == 255);
        }
        if (ip + lit_len > iend || op + lit_len > oend) return -1;
        if (lit_len > 0) {
            std::memcpy(op, ip, static_cast<size_t>(lit_len));
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= iend) break;
        if (ip + 2 > iend) return -1;
        const uint32_t offset = static_cast<uint32_t>(ip[0]) | (static_cast<uint32_t>(ip[1]) << 8);
        ip += 2;
        if (offset == 0 || offset > static_cast<uint32_t>(op - dst)) return -1;
        int match_len = (token & 0x0Fu) + 4;
        if ((token & 0x0Fu) == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                match_len += s;
                if (match_len > dst_capacity) return -1;
            } while (s == 255);
        }
        if (op + match_len > oend) return -1;
        uint8_t* cp = op - offset;
        for (int i = 0; i < match_len; ++i) *op++ = *cp++;
    }
    return static_cast<int>(op - dst);
}

}  // namespace cpcr
