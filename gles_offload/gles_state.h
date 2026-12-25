// gles_state.h
// -----------------------------------------------------------------------------
// Shared per-process policy, ShareGroup object tables, and per-thread
// ContextState shadow for Remote OpenGL ES 2.0/3.0 -> Browser WebGL2 offload.
// -----------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "gles_protocol.h"
#include "gles_transport.h"
#include "glsl_reflect.h"

namespace gles {

struct ShaderObj {
    uint32_t id = 0;
    uint32_t type = 0;
    std::string source;
    bool compiled = false;
    bool delete_pending = false;
};

struct ProgramObj {
    uint32_t id = 0;
    uint32_t vert_shader = 0;
    uint32_t frag_shader = 0;
    bool linked = false;
    bool delete_pending = false;
    std::unordered_map<std::string, uint32_t> explicit_attribs;
    ReflectedProgram reflected;
};

struct BufferObj {
    uint32_t id = 0;
    uint32_t size = 0;
    uint32_t usage = 0;
    // Shadow buffer for glMapBufferRange / glUnmapBuffer
    bool mapped = false;
    uint32_t map_offset = 0;
    uint32_t map_length = 0;
    uint32_t map_access = 0;
    std::vector<uint8_t> map_shadow;
};

struct VertexAttribState {
    bool enabled = false;
    int32_t size = 4;
    uint32_t type = 0x1406;  // GL_FLOAT
    bool normalized = false;
    bool is_integer = false;
    int32_t stride = 0;
    uint64_t offset = 0;
    const void* client_ptr = nullptr;
    uint32_t buffer_id = 0;
    uint32_t divisor = 0;
};

struct VaoState {
    uint32_t element_array_buffer = 0;
    VertexAttribState attribs[16]{};
};

// Shared across EGL contexts created with share_context != EGL_NO_CONTEXT
struct ShareGroup {
    std::mutex mu;
    std::atomic<uint32_t> next_obj_id{1};
    std::unordered_map<uint32_t, ShaderObj> shaders;
    std::unordered_map<uint32_t, ProgramObj> programs;
    std::unordered_map<uint32_t, BufferObj> buffers;

    uint32_t allocId() { return next_obj_id.fetch_add(1, std::memory_order_relaxed); }
};

struct ContextState {
    uint32_t id = 0;
    int client_version = 2;
    std::shared_ptr<ShareGroup> share;

    // Surface binding
    uint32_t draw_surface_id = 0;
    uint32_t surface_w = 720;
    uint32_t surface_h = 1280;
    uint32_t frame_seq = 0;

    // Bindings & pipeline shadow (for zero-RTT queries + redundant-state filtering)
    uint32_t current_program = 0;
    uint32_t array_buffer = 0;
    uint32_t uniform_buffer = 0;
    uint32_t copy_read_buffer = 0;
    uint32_t copy_write_buffer = 0;
    uint32_t pixel_unpack_buffer = 0;
    uint32_t pixel_pack_buffer = 0;
    uint32_t draw_fbo = 0;
    uint32_t read_fbo = 0;
    uint32_t bound_rbo = 0;
    uint32_t active_tex_unit = 0;  // 0..31
    uint32_t bound_tex_2d[32]{};
    uint32_t bound_tex_cube[32]{};
    uint32_t bound_tex_3d[32]{};
    uint32_t bound_tex_2d_array[32]{};

    uint32_t current_vao = 0;
    std::unordered_map<uint32_t, VaoState> vaos;

    int32_t unpack_alignment = 4;
    int32_t unpack_row_length = 0;
    int32_t unpack_skip_pixels = 0;
    int32_t unpack_skip_rows = 0;
    int32_t pack_alignment = 4;

    int32_t viewport[4] = {0, 0, 720, 1280};
    int32_t scissor[4] = {0, 0, 720, 1280};
    uint32_t last_error = 0;

    // Per-context command encoding buffer
    std::vector<uint8_t> cmd_buf;

    VaoState& activeVao() { return vaos[current_vao]; }

    void flushIfLarge(GlesTransport& transport) {
        if (cmd_buf.size() >= 256 * 1024) {
            transport.sendCommandBatch(id, frame_seq, false, cmd_buf);
            cmd_buf.clear();
        }
    }

    void flushSwap(GlesTransport& transport, uint32_t w, uint32_t h) {
        surface_w = w;
        surface_h = h;
        ++frame_seq;
        CmdWriter cw(cmd_buf);
        cw.op(OP_SWAP_BUFFERS);
        cw.u32(w);
        cw.u32(h);
        cw.u32(frame_seq);
        transport.sendCommandBatch(id, frame_seq, true, cmd_buf);
        cmd_buf.clear();
    }
};

// Pixel byte size helper for glTexImage2D / glTexSubImage2D
inline size_t computeTexImageBytes(int32_t w, int32_t h, uint32_t format, uint32_t type,
                                   int32_t unpack_alignment, int32_t unpack_row_length) {
    if (w <= 0 || h <= 0) return 0;
    size_t bpp = 4;
    switch (type) {
        case 0x8363:  // GL_UNSIGNED_SHORT_5_6_5
        case 0x8033:  // GL_UNSIGNED_SHORT_4_4_4_4
        case 0x8034:  // GL_UNSIGNED_SHORT_5_5_5_1
            bpp = 2;
            break;
        case 0x8368:  // GL_UNSIGNED_INT_2_10_10_10_REV
        case 0x8C3B:  // GL_UNSIGNED_INT_10F_11F_11F_REV
        case 0x8C3E:  // GL_UNSIGNED_INT_5_9_9_9_REV
        case 0x84FA:  // GL_UNSIGNED_INT_24_8
            bpp = 4;
            break;
        default: {
            size_t comps = 4;
            switch (format) {
                case 0x1903: case 0x8227: case 0x1906: case 0x1909: case 0x1902: comps = 1; break;  // RED, ALPHA, LUMINANCE, DEPTH
                case 0x8228: case 0x190A: comps = 2; break;  // RG, LUMINANCE_ALPHA
                case 0x1907: case 0x8D98: comps = 3; break;  // RGB
                default: comps = 4; break;  // RGBA, BGRA
            }
            size_t comp_sz = 1;
            switch (type) {
                case 0x1400: case 0x1401: comp_sz = 1; break;  // BYTE, UNSIGNED_BYTE
                case 0x1402: case 0x1403: case 0x140B: case 0x8D61: comp_sz = 2; break;  // SHORT, USHORT, HALF_FLOAT
                case 0x1404: case 0x1405: case 0x1406: comp_sz = 4; break;  // INT, UINT, FLOAT
                default: comp_sz = 1; break;
            }
            bpp = comps * comp_sz;
            break;
        }
    }
    const size_t row_px = (unpack_row_length > 0) ? static_cast<size_t>(unpack_row_length)
                                                  : static_cast<size_t>(w);
    const size_t raw_row = row_px * bpp;
    const size_t align = (unpack_alignment > 0) ? static_cast<size_t>(unpack_alignment) : 4;
    const size_t stride = (raw_row + align - 1) & ~(align - 1);
    return stride * static_cast<size_t>(h - 1) + static_cast<size_t>(w) * bpp;
}

inline size_t glTypeSize(uint32_t type) {
    switch (type) {
        case 0x1400: case 0x1401: return 1;  // BYTE, UNSIGNED_BYTE
        case 0x1402: case 0x1403: case 0x140B: case 0x8D61: return 2;  // SHORT, USHORT, HALF_FLOAT
        case 0x1404: case 0x1405: case 0x1406: case 0x140C: return 4;  // INT, UINT, FLOAT, FIXED
        default: return 4;
    }
}

// -----------------------------------------------------------------------------
// Exported C++ runtime API provided by libcloudphone_gles_core.so so that
// libEGL_*.so and libGLESv2_*.so (loaded with RTLD_LOCAL by Android libEGL)
// share the exact same ProcessPolicy, GlesTransport, and TLS ContextState.
// -----------------------------------------------------------------------------
#define CP_GLES_API __attribute__((visibility("default")))

CP_GLES_API bool isProcessOffloaded();
CP_GLES_API const std::string& currentProcessName();
CP_GLES_API GlesTransport& getTransport();
CP_GLES_API ContextState* getCurrentContext();
CP_GLES_API void setCurrentContext(ContextState* ctx);
CP_GLES_API uint32_t allocContextId();
CP_GLES_API void logDiag(const char* fmt, ...);

}  // namespace gles
