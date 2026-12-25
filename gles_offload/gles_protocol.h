// gles_protocol.h
// -----------------------------------------------------------------------------
// cloudphone-ultra: Remote OpenGL ES 2.0/3.0 -> Browser WebGL2 wire protocol.
//
// Shared header-only protocol used by:
//   - Android EGL/GLESv2 driver shims (gles_offload/egl_shim.cpp, gles2_shim.cpp)
//   - Host/container relay & state tracker (agent/gles_relay.h)
//   - Mirrored in browser WebGL2 executor (deploy/index.html)
// -----------------------------------------------------------------------------
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gles {

constexpr const char* kDefaultGlesSockPath = "/data/local/tmp/gles_offload.sock";
constexpr const char* kDefaultGlesConfPath = "/data/local/tmp/gles_offload.conf";

constexpr uint32_t kGlesMagic = 0x464F4C47u;  // "GLOF"
constexpr uint16_t kGlesVersion = 1;
constexpr uint32_t kDcChunkMaxPayload = 32 * 1024;

// Socket message types (between Android GLES shim <-> cloudphone_agent)
enum MsgType : uint16_t {
    MSG_CMD_BATCH = 1,          // Shim -> Agent -> Browser: GLES command stream batch
    MSG_HELLO_CAPS = 2,         // Browser -> Agent -> Shim: WebGL2 limits & extensions
    MSG_BOOTSTRAP_BEGIN = 3,    // Agent -> Browser: start of full GPU state snapshot
    MSG_BOOTSTRAP_END = 4,      // Agent -> Browser: end of full GPU state snapshot
    MSG_FRAME_ACK = 5,          // Browser -> Agent -> Shim: frame_seq rendered
    MSG_CONTEXT_LOST_RESYNC = 6,// Browser -> Agent: request fresh bootstrap snapshot
    MSG_DIAGNOSTIC = 7,         // Shim/Browser -> Agent: warning/error diagnostic text
    MSG_PROC_HELLO = 8,         // Shim -> Agent: process name & pid registration
};

// Socket / batch flags
constexpr uint16_t kMsgFlagLz4 = 1u << 0;
constexpr uint16_t kMsgFlagHasSwap = 1u << 1;

// WebRTC DataChannel "gles" chunk framing (8-byte header + payload)
constexpr uint8_t kDcTypeGlesChunk = 1;
constexpr uint8_t kDcTypeHelloCaps = 2;
constexpr uint8_t kDcTypeFrameAck = 3;
constexpr uint8_t kDcTypeResyncReq = 4;
constexpr uint8_t kDcTypeDiag = 5;

constexpr uint8_t kDcFlagFirst = 1u << 0;
constexpr uint8_t kDcFlagLast = 1u << 1;
constexpr uint8_t kDcFlagLz4 = 1u << 2;
constexpr uint8_t kDcFlagBootstrap = 1u << 3;

// Browser WebGL2 extension bitmask
constexpr uint32_t kExtEtc2 = 1u << 0;
constexpr uint32_t kExtAstc = 1u << 1;
constexpr uint32_t kExtS3tc = 1u << 2;
constexpr uint32_t kExtFloatColor = 1u << 3;
constexpr uint32_t kExtAniso = 1u << 4;
constexpr uint32_t kExtHalfFloat = 1u << 5;

#pragma pack(push, 1)
struct GlesMsgHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t msg_type;
    uint16_t flags;
    uint16_t reserved;
    uint32_t context_id;
    uint32_t frame_seq;
    uint32_t raw_bytes;     // uncompressed payload size
    uint32_t payload_bytes; // actual bytes following this header
};
static_assert(sizeof(GlesMsgHeader) == 28, "GlesMsgHeader size");

struct GlesDcChunkHeader {
    uint8_t type;
    uint8_t flags;
    uint16_t reserved;
    uint32_t seq;
};
static_assert(sizeof(GlesDcChunkHeader) == 8, "GlesDcChunkHeader size");

struct GlesBrowserCaps {
    uint32_t max_texture_size = 4096;
    uint32_t max_cube_map_texture_size = 4096;
    uint32_t max_3d_texture_size = 256;
    uint32_t max_renderbuffer_size = 4096;
    uint32_t max_vertex_attribs = 16;
    uint32_t max_vertex_uniform_vectors = 256;
    uint32_t max_fragment_uniform_vectors = 256;
    uint32_t max_varying_vectors = 15;
    uint32_t max_combined_texture_image_units = 32;
    uint32_t max_texture_image_units = 16;
    uint32_t max_vertex_texture_image_units = 16;
    uint32_t max_draw_buffers = 4;
    uint32_t max_color_attachments = 4;
    uint32_t max_uniform_buffer_bindings = 24;
    uint32_t max_samples = 4;
    uint32_t extensions_mask = 0;
};
static_assert(sizeof(GlesBrowserCaps) == 64, "GlesBrowserCaps size");

struct GlesFrameAck {
    uint32_t context_id;
    uint32_t frame_seq;
};
static_assert(sizeof(GlesFrameAck) == 8, "GlesFrameAck size");
#pragma pack(pop)

// GLES 2.0 / 3.0 wire opcodes.
// Keep numeric values stable; mirrored verbatim in deploy/index.html.
enum GlesOp : uint16_t {
    OP_NOP = 0,

    // Context & Surface lifecycle (1..19)
    OP_CREATE_CONTEXT = 1,
    OP_DESTROY_CONTEXT = 2,
    OP_MAKE_CURRENT = 3,
    OP_SURFACE_RESIZE = 4,
    OP_SWAP_BUFFERS = 5,

    // Shaders & Programs (20..49)
    OP_CREATE_SHADER = 20,
    OP_SHADER_SOURCE = 21,
    OP_COMPILE_SHADER = 22,
    OP_DELETE_SHADER = 23,
    OP_CREATE_PROGRAM = 24,
    OP_ATTACH_SHADER = 25,
    OP_DETACH_SHADER = 26,
    OP_BIND_ATTRIB_LOCATION = 27,
    OP_LINK_PROGRAM = 28,
    OP_USE_PROGRAM = 29,
    OP_DELETE_PROGRAM = 30,

    // Uniforms (50..79)
    OP_UNIFORM_1FV = 50,
    OP_UNIFORM_2FV = 51,
    OP_UNIFORM_3FV = 52,
    OP_UNIFORM_4FV = 53,
    OP_UNIFORM_1IV = 54,
    OP_UNIFORM_2IV = 55,
    OP_UNIFORM_3IV = 56,
    OP_UNIFORM_4IV = 57,
    OP_UNIFORM_1UIV = 58,
    OP_UNIFORM_2UIV = 59,
    OP_UNIFORM_3UIV = 60,
    OP_UNIFORM_4UIV = 61,
    OP_UNIFORM_MATRIX_2FV = 62,
    OP_UNIFORM_MATRIX_3FV = 63,
    OP_UNIFORM_MATRIX_4FV = 64,
    OP_UNIFORM_BLOCK_BINDING = 65,

    // Buffers & Scratch client-array uploads (80..99)
    OP_GEN_BUFFERS = 80,
    OP_DELETE_BUFFERS = 81,
    OP_BIND_BUFFER = 82,
    OP_BIND_BUFFER_BASE = 83,
    OP_BIND_BUFFER_RANGE = 84,
    OP_BUFFER_DATA = 85,
    OP_BUFFER_SUB_DATA = 86,
    OP_COPY_BUFFER_SUB_DATA = 87,
    OP_UPLOAD_SCRATCH_VBO = 88,
    OP_UPLOAD_SCRATCH_IBO = 89,

    // Textures & Samplers (100..129)
    OP_GEN_TEXTURES = 100,
    OP_DELETE_TEXTURES = 101,
    OP_ACTIVE_TEXTURE = 102,
    OP_BIND_TEXTURE = 103,
    OP_TEX_IMAGE_2D = 104,
    OP_TEX_SUB_IMAGE_2D = 105,
    OP_TEX_STORAGE_2D = 106,
    OP_COMPRESSED_TEX_IMAGE_2D = 107,
    OP_COMPRESSED_TEX_SUB_IMAGE_2D = 108,
    OP_TEX_IMAGE_3D = 109,
    OP_TEX_SUB_IMAGE_3D = 110,
    OP_TEX_STORAGE_3D = 111,
    OP_TEX_PARAMETER_I = 112,
    OP_TEX_PARAMETER_F = 113,
    OP_GENERATE_MIPMAP = 114,
    OP_PIXEL_STORE_I = 115,
    OP_COPY_TEX_IMAGE_2D = 116,
    OP_COPY_TEX_SUB_IMAGE_2D = 117,
    OP_GEN_SAMPLERS = 118,
    OP_DELETE_SAMPLERS = 119,
    OP_BIND_SAMPLER = 120,
    OP_SAMPLER_PARAMETER_I = 121,
    OP_SAMPLER_PARAMETER_F = 122,

    // Framebuffers, Renderbuffers, VAOs (130..159)
    OP_GEN_FRAMEBUFFERS = 130,
    OP_DELETE_FRAMEBUFFERS = 131,
    OP_BIND_FRAMEBUFFER = 132,
    OP_FRAMEBUFFER_TEXTURE_2D = 133,
    OP_FRAMEBUFFER_TEXTURE_LAYER = 134,
    OP_FRAMEBUFFER_RENDERBUFFER = 135,
    OP_DRAW_BUFFERS = 136,
    OP_READ_BUFFER = 137,
    OP_BLIT_FRAMEBUFFER = 138,
    OP_INVALIDATE_FRAMEBUFFER = 139,
    OP_GEN_RENDERBUFFERS = 140,
    OP_DELETE_RENDERBUFFERS = 141,
    OP_BIND_RENDERBUFFER = 142,
    OP_RENDERBUFFER_STORAGE = 143,
    OP_RENDERBUFFER_STORAGE_MULTISAMPLE = 144,
    OP_GEN_VERTEX_ARRAYS = 145,
    OP_DELETE_VERTEX_ARRAYS = 146,
    OP_BIND_VERTEX_ARRAY = 147,

    // Vertex Attributes (160..174)
    OP_ENABLE_VERTEX_ATTRIB_ARRAY = 160,
    OP_DISABLE_VERTEX_ATTRIB_ARRAY = 161,
    OP_VERTEX_ATTRIB_POINTER = 162,
    OP_VERTEX_ATTRIB_IPOINTER = 163,
    OP_VERTEX_ATTRIB_DIVISOR = 164,
    OP_VERTEX_ATTRIB_4F = 165,

    // Pipeline State (175..219)
    OP_VIEWPORT = 175,
    OP_SCISSOR = 176,
    OP_ENABLE = 177,
    OP_DISABLE = 178,
    OP_CLEAR_COLOR = 179,
    OP_CLEAR_DEPTHF = 180,
    OP_CLEAR_STENCIL = 181,
    OP_CLEAR = 182,
    OP_CLEAR_BUFFER_FV = 183,
    OP_CLEAR_BUFFER_IV = 184,
    OP_CLEAR_BUFFER_UIV = 185,
    OP_CLEAR_BUFFER_FI = 186,
    OP_COLOR_MASK = 187,
    OP_DEPTH_MASK = 188,
    OP_DEPTH_FUNC = 189,
    OP_DEPTH_RANGEF = 190,
    OP_BLEND_FUNC = 191,
    OP_BLEND_FUNC_SEPARATE = 192,
    OP_BLEND_EQUATION = 193,
    OP_BLEND_EQUATION_SEPARATE = 194,
    OP_BLEND_COLOR = 195,
    OP_CULL_FACE = 196,
    OP_FRONT_FACE = 197,
    OP_STENCIL_FUNC = 198,
    OP_STENCIL_FUNC_SEPARATE = 199,
    OP_STENCIL_OP = 200,
    OP_STENCIL_OP_SEPARATE = 201,
    OP_STENCIL_MASK = 202,
    OP_STENCIL_MASK_SEPARATE = 203,
    OP_POLYGON_OFFSET = 204,
    OP_LINE_WIDTH = 205,
    OP_SAMPLE_COVERAGE = 206,

    // Draw Calls (220..239)
    OP_DRAW_ARRAYS = 220,
    OP_DRAW_ELEMENTS = 221,
    OP_DRAW_ARRAYS_INSTANCED = 222,
    OP_DRAW_ELEMENTS_INSTANCED = 223,
    OP_DRAW_RANGE_ELEMENTS = 224,

    // Blob dedup cache (240..249)
    OP_BLOB_PUT = 240,
};

// -----------------------------------------------------------------------------
// Fast 64-bit FNV-1a hash for blob deduplication
// -----------------------------------------------------------------------------
inline uint64_t hash64(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

// -----------------------------------------------------------------------------
// Binary command stream encoder / decoder (little-endian)
// -----------------------------------------------------------------------------
class CmdWriter {
public:
    explicit CmdWriter(std::vector<uint8_t>& buf) : buf_(buf) {}

    void op(GlesOp code) { u16(static_cast<uint16_t>(code)); }
    void u8(uint8_t v) { buf_.push_back(v); }
    void u16(uint16_t v) { raw(&v, 2); }
    void i32(int32_t v) { raw(&v, 4); }
    void u32(uint32_t v) { raw(&v, 4); }
    void u64(uint64_t v) { raw(&v, 8); }
    void f32(float v) { raw(&v, 4); }

    void raw(const void* p, size_t n) {
        if (n == 0) return;
        const size_t off = buf_.size();
        buf_.resize(off + n);
        std::memcpy(buf_.data() + off, p, n);
    }

    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        raw(s.data(), s.size());
    }

    void bytes(const void* p, uint32_t n) {
        u32(n);
        if (p && n > 0) raw(p, n);
    }

    size_t size() const { return buf_.size(); }

private:
    std::vector<uint8_t>& buf_;
};

class CmdReader {
public:
    CmdReader(const uint8_t* data, size_t len) : data_(data), len_(len), pos_(0) {}

    bool eof() const { return pos_ >= len_; }
    size_t remaining() const { return pos_ <= len_ ? (len_ - pos_) : 0; }
    size_t pos() const { return pos_; }

    bool u8(uint8_t& out) { return readRaw(&out, 1); }
    bool u16(uint16_t& out) { return readRaw(&out, 2); }
    bool i32(int32_t& out) { return readRaw(&out, 4); }
    bool u32(uint32_t& out) { return readRaw(&out, 4); }
    bool u64(uint64_t& out) { return readRaw(&out, 8); }
    bool f32(float& out) { return readRaw(&out, 4); }

    bool readRaw(void* dst, size_t n) {
        if (n > remaining()) return false;
        if (n > 0) std::memcpy(dst, data_ + pos_, n);
        pos_ += n;
        return true;
    }

    bool skip(size_t n) {
        if (n > remaining()) return false;
        pos_ += n;
        return true;
    }

    bool str(std::string& out) {
        uint32_t n = 0;
        if (!u32(n) || n > remaining()) return false;
        out.assign(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return true;
    }

    bool slice(const uint8_t*& ptr, uint32_t& n) {
        if (!u32(n) || n > remaining()) return false;
        ptr = data_ + pos_;
        pos_ += n;
        return true;
    }

private:
    const uint8_t* data_;
    size_t len_;
    size_t pos_;
};

// -----------------------------------------------------------------------------
// Self-contained LZ4 block codec (standard LZ4 block format, matches JS decoder)
// -----------------------------------------------------------------------------
inline int lz4Bound(int src_size) {
    return src_size + (src_size / 255) + 16;
}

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

}  // namespace gles
