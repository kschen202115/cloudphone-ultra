// gles2_shim.cpp
// -----------------------------------------------------------------------------
// Drop-in vendor libGLESv2 wrapper for Redroid 12 (64-bit & 32-bit).
//
// - System processes (!isProcessOffloaded()):
//     Zero-overhead passthrough to stock SwiftShader libGLESv2 (*_stock.so).
// - All third-party apps / games (mode=all_apps):
//     Encodes OpenGL ES 2.0 / 3.0 commands into binary stream for Browser
//     WebGL2 execution, with 0ms-RTT local state/reflection queries and
//     client-side vertex/index array auto-upload. ZERO SwiftShader fallback.
// -----------------------------------------------------------------------------
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "gles_state.h"

#define GL_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

#if defined(__aarch64__) || defined(__x86_64__)
constexpr const char* kStockGlesPaths[] = {
    "/vendor/lib64/egl/libGLESv2_swiftshader_stock.so",
    "/vendor/lib64/egl/libGLESv2_emulation_stock.so",
    "/vendor/lib64/egl/libGLESv2_angle_stock.so",
};
#else
constexpr const char* kStockGlesPaths[] = {
    "/vendor/lib/egl/libGLESv2_swiftshader_stock.so",
    "/vendor/lib/egl/libGLESv2_emulation_stock.so",
    "/vendor/lib/egl/libGLESv2_angle_stock.so",
};
#endif

void* loadStockGles() {
    static void* handle = []() -> void* {
        if (const char* env = ::getenv("CLOUDPHONE_STOCK_GLES2")) {
            if (*env) {
                if (void* h = ::dlopen(env, RTLD_NOW | RTLD_LOCAL)) return h;
            }
        }
        for (const char* p : kStockGlesPaths) {
            if (void* h = ::dlopen(p, RTLD_NOW | RTLD_LOCAL)) return h;
        }
        return nullptr;
    }();
    return handle;
}

template <typename Fn>
Fn resolveStock(const char* sym) {
    void* h = loadStockGles();
    return h ? reinterpret_cast<Fn>(::dlsym(h, sym)) : nullptr;
}

#define PASSTHROUGH_VOID(name, sig, ...) \
    if (!gles::isProcessOffloaded()) { \
        static auto fn = resolveStock<void (*) sig>(#name); \
        if (fn) fn(__VA_ARGS__); \
        return; \
    }

#define PASSTHROUGH_RET(ret, defval, name, sig, ...) \
    if (!gles::isProcessOffloaded()) { \
        static auto fn = resolveStock<ret (*) sig>(#name); \
        return fn ? fn(__VA_ARGS__) : (defval); \
    }

// Upload client-side vertex arrays (when array_buffer == 0) into browser scratch VBO
void uploadClientVertexArrays(gles::ContextState* ctx, uint32_t max_vertex_exclusive) {
    if (max_vertex_exclusive == 0) return;
    auto& vao = ctx->activeVao();
    for (uint32_t i = 0; i < 16; ++i) {
        const auto& a = vao.attribs[i];
        if (!a.enabled || a.buffer_id != 0 || !a.client_ptr) continue;
        const size_t elem_sz = static_cast<size_t>(a.size) * gles::glTypeSize(a.type);
        const size_t stride = (a.stride > 0) ? static_cast<size_t>(a.stride) : elem_sz;
        const size_t total = (max_vertex_exclusive > 0)
                                 ? (static_cast<size_t>(max_vertex_exclusive - 1) * stride + elem_sz)
                                 : 0;
        if (total == 0 || total > 16 * 1024 * 1024) continue;
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_UPLOAD_SCRATCH_VBO);
        cw.u32(i);
        cw.i32(a.size);
        cw.u32(a.type);
        cw.u8(a.normalized ? 1 : 0);
        cw.u8(a.is_integer ? 1 : 0);
        cw.i32(static_cast<int32_t>(stride));
        cw.bytes(a.client_ptr, static_cast<uint32_t>(total));
    }
}

uint32_t computeMaxIndex(GLsizei count, GLenum type, const void* indices) {
    if (!indices || count <= 0) return 0;
    uint32_t max_idx = 0;
    if (type == GL_UNSIGNED_BYTE) {
        const auto* p = static_cast<const uint8_t*>(indices);
        for (GLsizei i = 0; i < count; ++i) max_idx = std::max<uint32_t>(max_idx, p[i]);
    } else if (type == GL_UNSIGNED_SHORT) {
        const auto* p = static_cast<const uint16_t*>(indices);
        for (GLsizei i = 0; i < count; ++i) max_idx = std::max<uint32_t>(max_idx, p[i]);
    } else if (type == GL_UNSIGNED_INT) {
        const auto* p = static_cast<const uint32_t*>(indices);
        for (GLsizei i = 0; i < count; ++i) max_idx = std::max<uint32_t>(max_idx, p[i]);
    }
    return max_idx + 1;
}

// Emit OP_BLOB_PUT BEFORE the parent texture/buffer opcode so the stream stays strictly framed.
inline bool prepareBlobRef(gles::ContextState* ctx, const void* data, uint32_t bytes,
                           uint64_t& out_hash) {
    if (!data || bytes < 4096) return false;
    out_hash = gles::hash64(data, bytes);
    if (gles::getTransport().markBlobSent(out_hash)) {
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_BLOB_PUT);
        cw.u64(out_hash);
        cw.bytes(data, bytes);
    }
    return true;
}

std::string buildExtensionsString(uint32_t ext_mask) {
    std::string s =
        "GL_OES_element_index_uint GL_OES_standard_derivatives GL_OES_vertex_array_object "
        "GL_OES_texture_float GL_OES_texture_half_float GL_OES_texture_half_float_linear "
        "GL_OES_packed_depth_stencil GL_OES_rgb8_rgba8 GL_EXT_blend_minmax "
        "GL_EXT_color_buffer_half_float GL_EXT_sRGB GL_OES_depth24 GL_OES_depth_texture";
    if (ext_mask & gles::kExtEtc2) s += " GL_OES_compressed_ETC1_RGB8_texture";
    if (ext_mask & gles::kExtAstc) s += " GL_KHR_texture_compression_astc_ldr";
    if (ext_mask & gles::kExtS3tc) s += " GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_dxt1";
    if (ext_mask & gles::kExtFloatColor) s += " GL_EXT_color_buffer_float";
    if (ext_mask & gles::kExtAniso) s += " GL_EXT_texture_filter_anisotropic";
    return s;
}

}  // namespace

// =============================================================================
// Queries (Zero-RTT local answers)
// =============================================================================
GL_EXPORT GLenum glGetError(void) {
    PASSTHROUGH_RET(GLenum, GL_NO_ERROR, glGetError, (void))
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return GL_NO_ERROR;
    GLenum e = ctx->last_error;
    ctx->last_error = GL_NO_ERROR;
    return e;
}

GL_EXPORT const GLubyte* glGetString(GLenum name) {
    PASSTHROUGH_RET(const GLubyte*, nullptr, glGetString, (GLenum), name)
    static std::string ext_cache;
    auto caps = gles::getTransport().caps();
    switch (name) {
        case GL_VENDOR: return reinterpret_cast<const GLubyte*>("CloudPhone WebGL2");
        case GL_RENDERER: return reinterpret_cast<const GLubyte*>("Browser WebGL2 GPU Offload");
        case GL_VERSION: return reinterpret_cast<const GLubyte*>("OpenGL ES 3.0 (CloudPhone WebGL2)");
        case GL_SHADING_LANGUAGE_VERSION:
            return reinterpret_cast<const GLubyte*>("OpenGL ES GLSL ES 3.00");
        case GL_EXTENSIONS:
            ext_cache = buildExtensionsString(caps.extensions_mask);
            return reinterpret_cast<const GLubyte*>(ext_cache.c_str());
        default: return reinterpret_cast<const GLubyte*>("");
    }
}

GL_EXPORT const GLubyte* glGetStringi(GLenum name, GLuint index) {
    PASSTHROUGH_RET(const GLubyte*, nullptr, glGetStringi, (GLenum, GLuint), name, index)
    if (name != GL_EXTENSIONS) return nullptr;
    static const char* kExts[] = {
        "GL_OES_element_index_uint",
        "GL_OES_standard_derivatives",
        "GL_OES_vertex_array_object",
        "GL_OES_texture_float",
        "GL_OES_texture_half_float",
        "GL_OES_packed_depth_stencil",
        "GL_EXT_color_buffer_float",
        "GL_EXT_color_buffer_half_float",
        "GL_EXT_texture_filter_anisotropic",
    };
    constexpr GLuint n = sizeof(kExts) / sizeof(kExts[0]);
    return index < n ? reinterpret_cast<const GLubyte*>(kExts[index]) : nullptr;
}

GL_EXPORT void glGetIntegerv(GLenum pname, GLint* data) {
    PASSTHROUGH_VOID(glGetIntegerv, (GLenum, GLint*), pname, data)
    if (!data) return;
    auto caps = gles::getTransport().caps();
    auto* ctx = gles::getCurrentContext();
    switch (pname) {
        case GL_MAJOR_VERSION: *data = 3; break;
        case GL_MINOR_VERSION: *data = 0; break;
        case GL_NUM_EXTENSIONS: *data = 9; break;
        case GL_MAX_TEXTURE_SIZE: *data = static_cast<GLint>(caps.max_texture_size); break;
        case GL_MAX_CUBE_MAP_TEXTURE_SIZE: *data = static_cast<GLint>(caps.max_cube_map_texture_size); break;
        case GL_MAX_3D_TEXTURE_SIZE: *data = static_cast<GLint>(caps.max_3d_texture_size); break;
        case GL_MAX_RENDERBUFFER_SIZE: *data = static_cast<GLint>(caps.max_renderbuffer_size); break;
        case GL_MAX_VERTEX_ATTRIBS: *data = static_cast<GLint>(caps.max_vertex_attribs); break;
        case GL_MAX_VERTEX_UNIFORM_VECTORS: *data = static_cast<GLint>(caps.max_vertex_uniform_vectors); break;
        case GL_MAX_FRAGMENT_UNIFORM_VECTORS: *data = static_cast<GLint>(caps.max_fragment_uniform_vectors); break;
        case GL_MAX_VARYING_VECTORS: *data = static_cast<GLint>(caps.max_varying_vectors); break;
        case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: *data = static_cast<GLint>(caps.max_combined_texture_image_units); break;
        case GL_MAX_TEXTURE_IMAGE_UNITS: *data = static_cast<GLint>(caps.max_texture_image_units); break;
        case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: *data = static_cast<GLint>(caps.max_vertex_texture_image_units); break;
        case GL_MAX_DRAW_BUFFERS: *data = static_cast<GLint>(caps.max_draw_buffers); break;
        case GL_MAX_COLOR_ATTACHMENTS: *data = static_cast<GLint>(caps.max_color_attachments); break;
        case GL_MAX_UNIFORM_BUFFER_BINDINGS: *data = static_cast<GLint>(caps.max_uniform_buffer_bindings); break;
        case GL_MAX_SAMPLES: *data = static_cast<GLint>(caps.max_samples); break;
        case GL_MAX_VIEWPORT_DIMS: data[0] = 4096; data[1] = 4096; break;
        case GL_SUBPIXEL_BITS: *data = 8; break;
        case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS: *data = 8; break;
        case GL_DEPTH_BITS: *data = 24; break;
        case GL_STENCIL_BITS: *data = 8; break;
        case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT: *data = 256; break;
        case GL_MAX_UNIFORM_BLOCK_SIZE: *data = 65536; break;
        case GL_MAX_ELEMENTS_VERTICES: *data = 65536; break;
        case GL_MAX_ELEMENTS_INDICES: *data = 65536; break;
        case GL_NUM_COMPRESSED_TEXTURE_FORMATS: {
            int cnt = 0;
            if (caps.extensions_mask & gles::kExtEtc2) cnt += 6;
            if (caps.extensions_mask & gles::kExtAstc) cnt += 4;
            if (caps.extensions_mask & gles::kExtS3tc) cnt += 4;
            *data = cnt;
            break;
        }
        case GL_COMPRESSED_TEXTURE_FORMATS: {
            int idx = 0;
            if (caps.extensions_mask & gles::kExtEtc2) {
                data[idx++] = 0x9274;  // GL_COMPRESSED_RGB8_ETC2
                data[idx++] = 0x9275;  // GL_COMPRESSED_SRGB8_ETC2
                data[idx++] = 0x9276;  // GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2
                data[idx++] = 0x9277;  // GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2
                data[idx++] = 0x9278;  // GL_COMPRESSED_RGBA8_ETC2_EAC
                data[idx++] = 0x9279;  // GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC
            }
            if (caps.extensions_mask & gles::kExtAstc) {
                data[idx++] = 0x93B0;  // GL_COMPRESSED_RGBA_ASTC_4x4_KHR
                data[idx++] = 0x93B4;  // GL_COMPRESSED_RGBA_ASTC_6x6_KHR
                data[idx++] = 0x93B7;  // GL_COMPRESSED_RGBA_ASTC_8x8_KHR
                data[idx++] = 0x93D0;  // GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR
            }
            if (caps.extensions_mask & gles::kExtS3tc) {
                data[idx++] = 0x83F0;  // GL_COMPRESSED_RGB_S3TC_DXT1_EXT
                data[idx++] = 0x83F1;  // GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                data[idx++] = 0x83F2;  // GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
                data[idx++] = 0x83F3;  // GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
            }
            break;
        }
        case GL_VIEWPORT:
            if (ctx) std::memcpy(data, ctx->viewport, 16);
            break;
        case GL_SCISSOR_BOX:
            if (ctx) std::memcpy(data, ctx->scissor, 16);
            break;
        case GL_CURRENT_PROGRAM: *data = ctx ? static_cast<GLint>(ctx->current_program) : 0; break;
        case GL_FRAMEBUFFER_BINDING: *data = ctx ? static_cast<GLint>(ctx->draw_fbo) : 0; break;
        case GL_READ_FRAMEBUFFER_BINDING: *data = ctx ? static_cast<GLint>(ctx->read_fbo) : 0; break;
        case GL_ARRAY_BUFFER_BINDING: *data = ctx ? static_cast<GLint>(ctx->array_buffer) : 0; break;
        case GL_ACTIVE_TEXTURE: *data = GL_TEXTURE0 + (ctx ? static_cast<GLint>(ctx->active_tex_unit) : 0); break;
        case GL_UNPACK_ALIGNMENT: *data = ctx ? ctx->unpack_alignment : 4; break;
        case GL_PACK_ALIGNMENT: *data = ctx ? ctx->pack_alignment : 4; break;
        default: *data = 0; break;
    }
}

GL_EXPORT void glGetFloatv(GLenum pname, GLfloat* data) {
    PASSTHROUGH_VOID(glGetFloatv, (GLenum, GLfloat*), pname, data)
    if (!data) return;
    switch (pname) {
        case GL_ALIASED_LINE_WIDTH_RANGE: data[0] = 1.0f; data[1] = 1.0f; break;
        case GL_ALIASED_POINT_SIZE_RANGE: data[0] = 1.0f; data[1] = 64.0f; break;
        case GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT: *data = 8.0f; break;
        default: {
            GLint iv = 0;
            glGetIntegerv(pname, &iv);
            *data = static_cast<GLfloat>(iv);
            break;
        }
    }
}

GL_EXPORT void glGetBooleanv(GLenum pname, GLboolean* data) {
    PASSTHROUGH_VOID(glGetBooleanv, (GLenum, GLboolean*), pname, data)
    if (!data) return;
    if (pname == GL_SHADER_COMPILER) { *data = GL_TRUE; return; }
    GLint iv = 0;
    glGetIntegerv(pname, &iv);
    *data = iv ? GL_TRUE : GL_FALSE;
}

GL_EXPORT void glGetShaderPrecisionFormat(GLenum shadertype, GLenum precisiontype,
                                          GLint* range, GLint* precision) {
    PASSTHROUGH_VOID(glGetShaderPrecisionFormat, (GLenum, GLenum, GLint*, GLint*),
                     shadertype, precisiontype, range, precision)
    (void)shadertype;
    if (range) {
        if (precisiontype == GL_HIGH_FLOAT || precisiontype == GL_MEDIUM_FLOAT) {
            range[0] = 127; range[1] = 127;
        } else {
            range[0] = 24; range[1] = 24;
        }
    }
    if (precision) *precision = (precisiontype == GL_HIGH_FLOAT) ? 23 : 16;
}

// =============================================================================
// Shaders & Programs (Zero-RTT reflection + WebGL2 sanitization)
// =============================================================================
GL_EXPORT GLuint glCreateShader(GLenum type) {
    PASSTHROUGH_RET(GLuint, 0, glCreateShader, (GLenum), type)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return 0;
    uint32_t id = ctx->share->allocId();
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        ctx->share->shaders[id] = gles::ShaderObj{id, type, "", false, false};
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CREATE_SHADER);
    cw.u32(id);
    cw.u32(type);
    return id;
}

GL_EXPORT void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string,
                              const GLint* length) {
    PASSTHROUGH_VOID(glShaderSource, (GLuint, GLsizei, const GLchar* const*, const GLint*),
                     shader, count, string, length)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || !string || count <= 0) return;
    std::string merged;
    for (GLsizei i = 0; i < count; ++i) {
        if (!string[i]) continue;
        if (length && length[i] >= 0) merged.append(string[i], static_cast<size_t>(length[i]));
        else merged.append(string[i]);
    }
    bool is_frag = false;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto it = ctx->share->shaders.find(shader);
        if (it != ctx->share->shaders.end()) {
            is_frag = (it->second.type == GL_FRAGMENT_SHADER);
            it->second.source = gles::sanitizeGlslForWebGL2(merged, is_frag);
            merged = it->second.source;
        }
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_SHADER_SOURCE);
    cw.u32(shader);
    cw.str(merged);
}

GL_EXPORT void glCompileShader(GLuint shader) {
    PASSTHROUGH_VOID(glCompileShader, (GLuint), shader)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto it = ctx->share->shaders.find(shader);
        if (it != ctx->share->shaders.end()) it->second.compiled = true;
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COMPILE_SHADER);
    cw.u32(shader);
}

GL_EXPORT void glDeleteShader(GLuint shader) {
    PASSTHROUGH_VOID(glDeleteShader, (GLuint), shader)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || shader == 0) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_SHADER);
    cw.u32(shader);
}

GL_EXPORT void glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    PASSTHROUGH_VOID(glGetShaderiv, (GLuint, GLenum, GLint*), shader, pname, params)
    if (!params) return;
    switch (pname) {
        case GL_COMPILE_STATUS: *params = GL_TRUE; break;
        case GL_INFO_LOG_LENGTH: *params = 0; break;
        case GL_DELETE_STATUS: *params = GL_FALSE; break;
        case GL_SHADER_TYPE: {
            auto* ctx = gles::getCurrentContext();
            *params = GL_VERTEX_SHADER;
            if (ctx) {
                std::lock_guard<std::mutex> lk(ctx->share->mu);
                auto it = ctx->share->shaders.find(shader);
                if (it != ctx->share->shaders.end()) *params = static_cast<GLint>(it->second.type);
            }
            break;
        }
        default: *params = 0; break;
    }
}

GL_EXPORT void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    PASSTHROUGH_VOID(glGetShaderInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*),
                     shader, bufSize, length, infoLog)
    (void)shader;
    if (length) *length = 0;
    if (infoLog && bufSize > 0) infoLog[0] = '\0';
}

GL_EXPORT GLuint glCreateProgram(void) {
    PASSTHROUGH_RET(GLuint, 0, glCreateProgram, (void))
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return 0;
    uint32_t id = ctx->share->allocId();
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        ctx->share->programs[id] = gles::ProgramObj{id, 0, 0, false, false, {}, {}};
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CREATE_PROGRAM);
    cw.u32(id);
    return id;
}

GL_EXPORT void glAttachShader(GLuint program, GLuint shader) {
    PASSTHROUGH_VOID(glAttachShader, (GLuint, GLuint), program, shader)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto pit = ctx->share->programs.find(program);
        auto sit = ctx->share->shaders.find(shader);
        if (pit != ctx->share->programs.end() && sit != ctx->share->shaders.end()) {
            if (sit->second.type == GL_VERTEX_SHADER) pit->second.vert_shader = shader;
            else if (sit->second.type == GL_FRAGMENT_SHADER) pit->second.frag_shader = shader;
        }
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_ATTACH_SHADER);
    cw.u32(program);
    cw.u32(shader);
}

GL_EXPORT void glDetachShader(GLuint program, GLuint shader) {
    PASSTHROUGH_VOID(glDetachShader, (GLuint, GLuint), program, shader)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DETACH_SHADER);
    cw.u32(program);
    cw.u32(shader);
}

GL_EXPORT void glBindAttribLocation(GLuint program, GLuint index, const GLchar* name) {
    PASSTHROUGH_VOID(glBindAttribLocation, (GLuint, GLuint, const GLchar*), program, index, name)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || !name) return;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto pit = ctx->share->programs.find(program);
        if (pit != ctx->share->programs.end()) pit->second.explicit_attribs[name] = index;
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_ATTRIB_LOCATION);
    cw.u32(program);
    cw.u32(index);
    cw.str(name);
}

GL_EXPORT void glLinkProgram(GLuint program) {
    PASSTHROUGH_VOID(glLinkProgram, (GLuint), program)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;

    gles::ReflectedProgram refl;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto pit = ctx->share->programs.find(program);
        if (pit != ctx->share->programs.end()) {
            std::string vsrc, fsrc;
            auto vit = ctx->share->shaders.find(pit->second.vert_shader);
            auto fit = ctx->share->shaders.find(pit->second.frag_shader);
            if (vit != ctx->share->shaders.end()) vsrc = vit->second.source;
            if (fit != ctx->share->shaders.end()) fsrc = fit->second.source;
            pit->second.reflected = gles::reflectProgram(vsrc, fsrc, pit->second.explicit_attribs);
            pit->second.linked = true;
            refl = pit->second.reflected;
        }
    }

    // Emit OP_LINK_PROGRAM carrying reflected attribute, uniform, and UBO binding tables
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_LINK_PROGRAM);
    cw.u32(program);
    cw.u32(static_cast<uint32_t>(refl.attribs.size()));
    for (const auto& a : refl.attribs) {
        cw.str(a.name);
        cw.i32(a.location);
    }
    cw.u32(static_cast<uint32_t>(refl.uniform_bindings.size()));
    for (const auto& ub : refl.uniform_bindings) {
        cw.str(ub.first);
        cw.i32(ub.second);
    }
    cw.u32(static_cast<uint32_t>(refl.uniform_blocks.size()));
    for (const auto& b : refl.uniform_blocks) {
        cw.str(b.name);
        cw.u32(b.block_index);
    }
    // Immediately flush linked programs so shared EGL contexts (e.g. Unity worker
    // threads that never call eglSwapBuffers) make programs visible to the main
    // render thread before glUseProgram().
    if (!ctx->cmd_buf.empty()) {
        gles::getTransport().sendCommandBatch(ctx->id, ctx->frame_seq, false, ctx->cmd_buf);
        ctx->cmd_buf.clear();
    }
}

GL_EXPORT void glUseProgram(GLuint program) {
    PASSTHROUGH_VOID(glUseProgram, (GLuint), program)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (ctx->current_program == program) return;
    ctx->current_program = program;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_USE_PROGRAM);
    cw.u32(program);
}

GL_EXPORT void glDeleteProgram(GLuint program) {
    PASSTHROUGH_VOID(glDeleteProgram, (GLuint), program)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || program == 0) return;
    if (ctx->current_program == program) ctx->current_program = 0;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        ctx->share->programs.erase(program);
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_PROGRAM);
    cw.u32(program);
}

GL_EXPORT void glGetProgramiv(GLuint program, GLenum pname, GLint* params) {
    PASSTHROUGH_VOID(glGetProgramiv, (GLuint, GLenum, GLint*), program, pname, params)
    if (!params) return;
    auto* ctx = gles::getCurrentContext();
    if (!ctx) { *params = 0; return; }
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    switch (pname) {
        case GL_LINK_STATUS: *params = GL_TRUE; break;
        case GL_VALIDATE_STATUS: *params = GL_TRUE; break;
        case GL_INFO_LOG_LENGTH: *params = 0; break;
        case GL_ACTIVE_ATTRIBUTES:
            *params = (it != ctx->share->programs.end())
                          ? static_cast<GLint>(it->second.reflected.attribs.size())
                          : 0;
            break;
        case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH: *params = 64; break;
        case GL_ACTIVE_UNIFORMS:
            *params = (it != ctx->share->programs.end())
                          ? static_cast<GLint>(it->second.reflected.uniforms.size())
                          : 0;
            break;
        case GL_ACTIVE_UNIFORM_MAX_LENGTH: *params = 64; break;
        case GL_ACTIVE_UNIFORM_BLOCKS:
            *params = (it != ctx->share->programs.end())
                          ? static_cast<GLint>(it->second.reflected.uniform_blocks.size())
                          : 0;
            break;
        case GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH: *params = 64; break;
        default: *params = 0; break;
    }
}

GL_EXPORT void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    PASSTHROUGH_VOID(glGetProgramInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*),
                     program, bufSize, length, infoLog)
    (void)program;
    if (length) *length = 0;
    if (infoLog && bufSize > 0) infoLog[0] = '\0';
}

GL_EXPORT GLint glGetAttribLocation(GLuint program, const GLchar* name) {
    PASSTHROUGH_RET(GLint, -1, glGetAttribLocation, (GLuint, const GLchar*), program, name)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || !name) return -1;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end()) return -1;
    return it->second.reflected.getAttribLocation(name);
}

GL_EXPORT GLint glGetUniformLocation(GLuint program, const GLchar* name) {
    PASSTHROUGH_RET(GLint, -1, glGetUniformLocation, (GLuint, const GLchar*), program, name)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || !name) return -1;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end()) return -1;
    return it->second.reflected.getUniformLocation(name);
}

GL_EXPORT GLuint glGetUniformBlockIndex(GLuint program, const GLchar* uniformBlockName) {
    PASSTHROUGH_RET(GLuint, GL_INVALID_INDEX, glGetUniformBlockIndex, (GLuint, const GLchar*),
                    program, uniformBlockName)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || !uniformBlockName) return GL_INVALID_INDEX;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end()) return GL_INVALID_INDEX;
    return it->second.reflected.getUniformBlockIndex(uniformBlockName);
}

GL_EXPORT void glGetActiveAttrib(GLuint program, GLuint index, GLsizei bufSize, GLsizei* length,
                                 GLint* size, GLenum* type, GLchar* name) {
    PASSTHROUGH_VOID(glGetActiveAttrib,
                     (GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*),
                     program, index, bufSize, length, size, type, name)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end() || index >= it->second.reflected.attribs.size()) return;
    const auto& a = it->second.reflected.attribs[index];
    if (size) *size = a.array_size;
    if (type) *type = a.gl_type;
    if (name && bufSize > 0) {
        size_t n = std::min<size_t>(a.name.size(), static_cast<size_t>(bufSize - 1));
        std::memcpy(name, a.name.data(), n);
        name[n] = '\0';
        if (length) *length = static_cast<GLsizei>(n);
    }
}

GL_EXPORT void glGetActiveUniform(GLuint program, GLuint index, GLsizei bufSize, GLsizei* length,
                                  GLint* size, GLenum* type, GLchar* name) {
    PASSTHROUGH_VOID(glGetActiveUniform,
                     (GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*),
                     program, index, bufSize, length, size, type, name)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end() || index >= it->second.reflected.uniforms.size()) return;
    const auto& u = it->second.reflected.uniforms[index];
    if (size) *size = u.array_size;
    if (type) *type = u.gl_type;
    if (name && bufSize > 0) {
        size_t n = std::min<size_t>(u.name.size(), static_cast<size_t>(bufSize - 1));
        std::memcpy(name, u.name.data(), n);
        name[n] = '\0';
        if (length) *length = static_cast<GLsizei>(n);
    }
}

GL_EXPORT void glUniformBlockBinding(GLuint program, GLuint uniformBlockIndex,
                                     GLuint uniformBlockBinding) {
    PASSTHROUGH_VOID(glUniformBlockBinding, (GLuint, GLuint, GLuint),
                     program, uniformBlockIndex, uniformBlockBinding)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto it = ctx->share->programs.find(program);
        if (it != ctx->share->programs.end() &&
            uniformBlockIndex < it->second.reflected.uniform_blocks.size()) {
            it->second.reflected.uniform_blocks[uniformBlockIndex].binding = uniformBlockBinding;
        }
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_UNIFORM_BLOCK_BINDING);
    cw.u32(program);
    cw.u32(uniformBlockIndex);
    cw.u32(uniformBlockBinding);
}

GL_EXPORT void glGetActiveUniformBlockName(GLuint program, GLuint uniformBlockIndex,
                                           GLsizei bufSize, GLsizei* length,
                                           GLchar* uniformBlockName) {
    PASSTHROUGH_VOID(glGetActiveUniformBlockName,
                     (GLuint, GLuint, GLsizei, GLsizei*, GLchar*),
                     program, uniformBlockIndex, bufSize, length, uniformBlockName)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end() ||
        uniformBlockIndex >= it->second.reflected.uniform_blocks.size()) {
        if (length) *length = 0;
        if (uniformBlockName && bufSize > 0) uniformBlockName[0] = '\0';
        return;
    }
    const std::string& nm = it->second.reflected.uniform_blocks[uniformBlockIndex].name;
    GLsizei cp = (bufSize > 0) ? std::min<GLsizei>(bufSize - 1, static_cast<GLsizei>(nm.size())) : 0;
    if (uniformBlockName && bufSize > 0) {
        std::memcpy(uniformBlockName, nm.data(), static_cast<size_t>(cp));
        uniformBlockName[cp] = '\0';
    }
    if (length) *length = cp;
}

GL_EXPORT void glGetActiveUniformBlockiv(GLuint program, GLuint uniformBlockIndex,
                                         GLenum pname, GLint* params) {
    PASSTHROUGH_VOID(glGetActiveUniformBlockiv, (GLuint, GLuint, GLenum, GLint*),
                     program, uniformBlockIndex, pname, params)
    if (!params) return;
    auto* ctx = gles::getCurrentContext();
    if (!ctx) { *params = 0; return; }
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end() ||
        uniformBlockIndex >= it->second.reflected.uniform_blocks.size()) {
        *params = 0;
        return;
    }
    const auto& blk = it->second.reflected.uniform_blocks[uniformBlockIndex];
    switch (pname) {
        case GL_UNIFORM_BLOCK_BINDING: *params = static_cast<GLint>(blk.binding); break;
        case GL_UNIFORM_BLOCK_DATA_SIZE: *params = blk.data_size; break;
        case GL_UNIFORM_BLOCK_NAME_LENGTH: *params = static_cast<GLint>(blk.name.size() + 1); break;
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS:
            *params = static_cast<GLint>(blk.active_uniform_indices.size());
            break;
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES:
            for (size_t i = 0; i < blk.active_uniform_indices.size(); ++i) {
                params[i] = blk.active_uniform_indices[i];
            }
            break;
        case GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER: *params = blk.ref_vert ? GL_TRUE : GL_FALSE; break;
        case GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER: *params = blk.ref_frag ? GL_TRUE : GL_FALSE; break;
        default: *params = 0; break;
    }
}

GL_EXPORT void glGetActiveUniformsiv(GLuint program, GLsizei uniformCount,
                                     const GLuint* uniformIndices, GLenum pname, GLint* params) {
    PASSTHROUGH_VOID(glGetActiveUniformsiv,
                     (GLuint, GLsizei, const GLuint*, GLenum, GLint*),
                     program, uniformCount, uniformIndices, pname, params)
    if (!uniformIndices || !params || uniformCount <= 0) return;
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    if (it == ctx->share->programs.end()) return;
    const auto& us = it->second.reflected.uniforms;
    for (GLsizei i = 0; i < uniformCount; ++i) {
        GLuint idx = uniformIndices[i];
        if (idx >= us.size()) { params[i] = -1; continue; }
        const auto& u = us[idx];
        switch (pname) {
            case GL_UNIFORM_TYPE: params[i] = static_cast<GLint>(u.gl_type); break;
            case GL_UNIFORM_SIZE: params[i] = u.array_size; break;
            case GL_UNIFORM_NAME_LENGTH: params[i] = static_cast<GLint>(u.name.size() + 1); break;
            case GL_UNIFORM_BLOCK_INDEX: params[i] = u.block_index; break;
            case GL_UNIFORM_OFFSET: params[i] = u.offset; break;
            case GL_UNIFORM_ARRAY_STRIDE: params[i] = u.array_stride; break;
            case GL_UNIFORM_MATRIX_STRIDE: params[i] = u.matrix_stride; break;
            case GL_UNIFORM_IS_ROW_MAJOR: params[i] = GL_FALSE; break;
            default: params[i] = 0; break;
        }
    }
}

GL_EXPORT void glGetUniformIndices(GLuint program, GLsizei uniformCount,
                                   const GLchar* const* uniformNames, GLuint* uniformIndices) {
    PASSTHROUGH_VOID(glGetUniformIndices,
                     (GLuint, GLsizei, const GLchar* const*, GLuint*),
                     program, uniformCount, uniformNames, uniformIndices)
    if (!uniformNames || !uniformIndices || uniformCount <= 0) return;
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->programs.find(program);
    for (GLsizei i = 0; i < uniformCount; ++i) {
        uniformIndices[i] = GL_INVALID_INDEX;
        if (it == ctx->share->programs.end() || !uniformNames[i]) continue;
        std::string target(uniformNames[i]);
        const auto& us = it->second.reflected.uniforms;
        for (size_t j = 0; j < us.size(); ++j) {
            if (us[j].name == target || us[j].name == target + "[0]") {
                uniformIndices[i] = static_cast<GLuint>(j);
                break;
            }
        }
    }
}

// =============================================================================
// Uniforms
// =============================================================================
#define EMIT_UNIFORM_VEC(op_code, elem_t, comps, loc, count, val) \
    do { \
        auto* ctx = gles::getCurrentContext(); \
        if (!ctx || (loc) < 0 || (count) <= 0 || !(val)) return; \
        gles::CmdWriter cw(ctx->cmd_buf); \
        cw.op(gles::op_code); \
        cw.i32(loc); \
        cw.u32(static_cast<uint32_t>(count)); \
        cw.raw(val, static_cast<size_t>(count) * (comps) * sizeof(elem_t)); \
    } while (0)

GL_EXPORT void glUniform1f(GLint loc, GLfloat v0) {
    PASSTHROUGH_VOID(glUniform1f, (GLint, GLfloat), loc, v0)
    EMIT_UNIFORM_VEC(OP_UNIFORM_1FV, float, 1, loc, 1, &v0);
}
GL_EXPORT void glUniform2f(GLint loc, GLfloat v0, GLfloat v1) {
    PASSTHROUGH_VOID(glUniform2f, (GLint, GLfloat, GLfloat), loc, v0, v1)
    float v[2] = {v0, v1};
    EMIT_UNIFORM_VEC(OP_UNIFORM_2FV, float, 2, loc, 1, v);
}
GL_EXPORT void glUniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2) {
    PASSTHROUGH_VOID(glUniform3f, (GLint, GLfloat, GLfloat, GLfloat), loc, v0, v1, v2)
    float v[3] = {v0, v1, v2};
    EMIT_UNIFORM_VEC(OP_UNIFORM_3FV, float, 3, loc, 1, v);
}
GL_EXPORT void glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    PASSTHROUGH_VOID(glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat), loc, v0, v1, v2, v3)
    float v[4] = {v0, v1, v2, v3};
    EMIT_UNIFORM_VEC(OP_UNIFORM_4FV, float, 4, loc, 1, v);
}
GL_EXPORT void glUniform1fv(GLint loc, GLsizei count, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniform1fv, (GLint, GLsizei, const GLfloat*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_1FV, float, 1, loc, count, val);
}
GL_EXPORT void glUniform2fv(GLint loc, GLsizei count, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniform2fv, (GLint, GLsizei, const GLfloat*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_2FV, float, 2, loc, count, val);
}
GL_EXPORT void glUniform3fv(GLint loc, GLsizei count, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniform3fv, (GLint, GLsizei, const GLfloat*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_3FV, float, 3, loc, count, val);
}
GL_EXPORT void glUniform4fv(GLint loc, GLsizei count, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniform4fv, (GLint, GLsizei, const GLfloat*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_4FV, float, 4, loc, count, val);
}
GL_EXPORT void glUniform1i(GLint loc, GLint v0) {
    PASSTHROUGH_VOID(glUniform1i, (GLint, GLint), loc, v0)
    EMIT_UNIFORM_VEC(OP_UNIFORM_1IV, int32_t, 1, loc, 1, &v0);
}
GL_EXPORT void glUniform2i(GLint loc, GLint v0, GLint v1) {
    PASSTHROUGH_VOID(glUniform2i, (GLint, GLint, GLint), loc, v0, v1)
    int32_t v[2] = {v0, v1};
    EMIT_UNIFORM_VEC(OP_UNIFORM_2IV, int32_t, 2, loc, 1, v);
}
GL_EXPORT void glUniform3i(GLint loc, GLint v0, GLint v1, GLint v2) {
    PASSTHROUGH_VOID(glUniform3i, (GLint, GLint, GLint, GLint), loc, v0, v1, v2)
    int32_t v[3] = {v0, v1, v2};
    EMIT_UNIFORM_VEC(OP_UNIFORM_3IV, int32_t, 3, loc, 1, v);
}
GL_EXPORT void glUniform4i(GLint loc, GLint v0, GLint v1, GLint v2, GLint v3) {
    PASSTHROUGH_VOID(glUniform4i, (GLint, GLint, GLint, GLint, GLint), loc, v0, v1, v2, v3)
    int32_t v[4] = {v0, v1, v2, v3};
    EMIT_UNIFORM_VEC(OP_UNIFORM_4IV, int32_t, 4, loc, 1, v);
}
GL_EXPORT void glUniform1iv(GLint loc, GLsizei count, const GLint* val) {
    PASSTHROUGH_VOID(glUniform1iv, (GLint, GLsizei, const GLint*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_1IV, int32_t, 1, loc, count, val);
}
GL_EXPORT void glUniform2iv(GLint loc, GLsizei count, const GLint* val) {
    PASSTHROUGH_VOID(glUniform2iv, (GLint, GLsizei, const GLint*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_2IV, int32_t, 2, loc, count, val);
}
GL_EXPORT void glUniform3iv(GLint loc, GLsizei count, const GLint* val) {
    PASSTHROUGH_VOID(glUniform3iv, (GLint, GLsizei, const GLint*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_3IV, int32_t, 3, loc, count, val);
}
GL_EXPORT void glUniform4iv(GLint loc, GLsizei count, const GLint* val) {
    PASSTHROUGH_VOID(glUniform4iv, (GLint, GLsizei, const GLint*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_4IV, int32_t, 4, loc, count, val);
}
GL_EXPORT void glUniform1ui(GLint loc, GLuint v0) {
    PASSTHROUGH_VOID(glUniform1ui, (GLint, GLuint), loc, v0)
    EMIT_UNIFORM_VEC(OP_UNIFORM_1UIV, uint32_t, 1, loc, 1, &v0);
}
GL_EXPORT void glUniform1uiv(GLint loc, GLsizei count, const GLuint* val) {
    PASSTHROUGH_VOID(glUniform1uiv, (GLint, GLsizei, const GLuint*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_1UIV, uint32_t, 1, loc, count, val);
}
GL_EXPORT void glUniform4uiv(GLint loc, GLsizei count, const GLuint* val) {
    PASSTHROUGH_VOID(glUniform4uiv, (GLint, GLsizei, const GLuint*), loc, count, val)
    EMIT_UNIFORM_VEC(OP_UNIFORM_4UIV, uint32_t, 4, loc, count, val);
}

#define EMIT_UNIFORM_MAT(op_code, elems, loc, count, transpose, val) \
    do { \
        auto* ctx = gles::getCurrentContext(); \
        if (!ctx || (loc) < 0 || (count) <= 0 || !(val)) return; \
        gles::CmdWriter cw(ctx->cmd_buf); \
        cw.op(gles::op_code); \
        cw.i32(loc); \
        cw.u32(static_cast<uint32_t>(count)); \
        cw.u8((transpose) ? 1 : 0); \
        cw.raw(val, static_cast<size_t>(count) * (elems) * sizeof(float)); \
    } while (0)

GL_EXPORT void glUniformMatrix2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniformMatrix2fv, (GLint, GLsizei, GLboolean, const GLfloat*), loc, count, transpose, val)
    EMIT_UNIFORM_MAT(OP_UNIFORM_MATRIX_2FV, 4, loc, count, transpose, val);
}
GL_EXPORT void glUniformMatrix3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniformMatrix3fv, (GLint, GLsizei, GLboolean, const GLfloat*), loc, count, transpose, val)
    EMIT_UNIFORM_MAT(OP_UNIFORM_MATRIX_3FV, 9, loc, count, transpose, val);
}
GL_EXPORT void glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    PASSTHROUGH_VOID(glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat*), loc, count, transpose, val)
    EMIT_UNIFORM_MAT(OP_UNIFORM_MATRIX_4FV, 16, loc, count, transpose, val);
}

// =============================================================================
// Buffers & MapBufferRange
// =============================================================================
GL_EXPORT void glGenBuffers(GLsizei n, GLuint* buffers) {
    PASSTHROUGH_VOID(glGenBuffers, (GLsizei, GLuint*), n, buffers)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !buffers) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GEN_BUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) {
        buffers[i] = ctx->share->allocId();
        cw.u32(buffers[i]);
    }
}

GL_EXPORT void glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    PASSTHROUGH_VOID(glDeleteBuffers, (GLsizei, const GLuint*), n, buffers)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !buffers) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_BUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    for (GLsizei i = 0; i < n; ++i) {
        ctx->share->buffers.erase(buffers[i]);
        cw.u32(buffers[i]);
    }
}

GL_EXPORT void glBindBuffer(GLenum target, GLuint buffer) {
    PASSTHROUGH_VOID(glBindBuffer, (GLenum, GLuint), target, buffer)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (target == GL_ARRAY_BUFFER) {
        if (ctx->array_buffer == buffer) return;
        ctx->array_buffer = buffer;
    } else if (target == GL_ELEMENT_ARRAY_BUFFER) {
        ctx->activeVao().element_array_buffer = buffer;
    } else if (target == GL_UNIFORM_BUFFER) {
        ctx->uniform_buffer = buffer;
    } else if (target == GL_COPY_READ_BUFFER) {
        ctx->copy_read_buffer = buffer;
    } else if (target == GL_COPY_WRITE_BUFFER) {
        ctx->copy_write_buffer = buffer;
    } else if (target == GL_PIXEL_UNPACK_BUFFER) {
        ctx->pixel_unpack_buffer = buffer;
    } else if (target == GL_PIXEL_PACK_BUFFER) {
        ctx->pixel_pack_buffer = buffer;
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_BUFFER);
    cw.u32(target);
    cw.u32(buffer);
}

GL_EXPORT void glBindBufferBase(GLenum target, GLuint index, GLuint buffer) {
    PASSTHROUGH_VOID(glBindBufferBase, (GLenum, GLuint, GLuint), target, index, buffer)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (target == GL_UNIFORM_BUFFER) ctx->uniform_buffer = buffer;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_BUFFER_BASE);
    cw.u32(target);
    cw.u32(index);
    cw.u32(buffer);
}

GL_EXPORT void glBindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset,
                                 GLsizeiptr size) {
    PASSTHROUGH_VOID(glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr),
                     target, index, buffer, offset, size)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (target == GL_UNIFORM_BUFFER) ctx->uniform_buffer = buffer;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_BUFFER_RANGE);
    cw.u32(target);
    cw.u32(index);
    cw.u32(buffer);
    cw.u32(static_cast<uint32_t>(offset));
    cw.u32(static_cast<uint32_t>(size));
}

GL_EXPORT void glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
    PASSTHROUGH_VOID(glBufferData, (GLenum, GLsizeiptr, const void*, GLenum), target, size, data, usage)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || size < 0) return;
    uint32_t bound_id = 0;
    switch (target) {
        case GL_ARRAY_BUFFER: bound_id = ctx->array_buffer; break;
        case GL_ELEMENT_ARRAY_BUFFER: bound_id = ctx->activeVao().element_array_buffer; break;
        case GL_UNIFORM_BUFFER: bound_id = ctx->uniform_buffer; break;
        case GL_COPY_READ_BUFFER: bound_id = ctx->copy_read_buffer; break;
        case GL_COPY_WRITE_BUFFER: bound_id = ctx->copy_write_buffer; break;
        case GL_PIXEL_UNPACK_BUFFER: bound_id = ctx->pixel_unpack_buffer; break;
        case GL_PIXEL_PACK_BUFFER: bound_id = ctx->pixel_pack_buffer; break;
        default: break;
    }
    if (bound_id) {
        std::lock_guard<std::mutex> lk(ctx->share->mu);
        auto& bo = ctx->share->buffers[bound_id];
        bo.id = bound_id;
        bo.size = static_cast<uint32_t>(size);
        bo.usage = usage;
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BUFFER_DATA);
    cw.u32(target);
    cw.u32(static_cast<uint32_t>(size));
    cw.u32(usage);
    cw.u8(data ? 1 : 0);
    if (data && size > 0) cw.raw(data, static_cast<size_t>(size));
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void* data) {
    PASSTHROUGH_VOID(glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void*),
                     target, offset, size, data)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || size <= 0 || !data) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BUFFER_SUB_DATA);
    cw.u32(target);
    cw.u32(static_cast<uint32_t>(offset));
    cw.bytes(data, static_cast<uint32_t>(size));
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glCopyBufferSubData(GLenum readTarget, GLenum writeTarget, GLintptr readOffset,
                                   GLintptr writeOffset, GLsizeiptr size) {
    PASSTHROUGH_VOID(glCopyBufferSubData, (GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr),
                     readTarget, writeTarget, readOffset, writeOffset, size)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COPY_BUFFER_SUB_DATA);
    cw.u32(readTarget);
    cw.u32(writeTarget);
    cw.u32(static_cast<uint32_t>(readOffset));
    cw.u32(static_cast<uint32_t>(writeOffset));
    cw.u32(static_cast<uint32_t>(size));
}

static inline uint32_t boundBufferForTarget(gles::ContextState* ctx, GLenum target) {
    switch (target) {
        case GL_ARRAY_BUFFER: return ctx->array_buffer;
        case GL_ELEMENT_ARRAY_BUFFER: return ctx->activeVao().element_array_buffer;
        case GL_UNIFORM_BUFFER: return ctx->uniform_buffer;
        case GL_COPY_READ_BUFFER: return ctx->copy_read_buffer;
        case GL_COPY_WRITE_BUFFER: return ctx->copy_write_buffer;
        case GL_PIXEL_UNPACK_BUFFER: return ctx->pixel_unpack_buffer;
        case GL_PIXEL_PACK_BUFFER: return ctx->pixel_pack_buffer;
        default: return 0;
    }
}

GL_EXPORT void* glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length,
                                 GLbitfield access) {
    PASSTHROUGH_RET(void*, nullptr, glMapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield),
                    target, offset, length, access)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || length <= 0) return nullptr;
    uint32_t bound_id = boundBufferForTarget(ctx, target);
    if (!bound_id) return nullptr;
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto& bo = ctx->share->buffers[bound_id];
    bo.mapped = true;
    bo.map_offset = static_cast<uint32_t>(offset);
    bo.map_length = static_cast<uint32_t>(length);
    bo.map_access = access;
    bo.map_shadow.resize(static_cast<size_t>(length));
    return bo.map_shadow.data();
}

GL_EXPORT void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    PASSTHROUGH_VOID(glFlushMappedBufferRange, (GLenum, GLintptr, GLsizeiptr), target, offset, length)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || length <= 0) return;
    uint32_t bound_id = boundBufferForTarget(ctx, target);
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->buffers.find(bound_id);
    if (it == ctx->share->buffers.end() || !it->second.mapped) return;
    auto& bo = it->second;
    if (offset >= 0 && static_cast<size_t>(offset + length) <= bo.map_shadow.size()) {
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_BUFFER_SUB_DATA);
        cw.u32(target);
        cw.u32(bo.map_offset + static_cast<uint32_t>(offset));
        cw.bytes(bo.map_shadow.data() + offset, static_cast<uint32_t>(length));
    }
}

GL_EXPORT GLboolean glUnmapBuffer(GLenum target) {
    PASSTHROUGH_RET(GLboolean, GL_TRUE, glUnmapBuffer, (GLenum), target)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return GL_FALSE;
    uint32_t bound_id = boundBufferForTarget(ctx, target);
    std::lock_guard<std::mutex> lk(ctx->share->mu);
    auto it = ctx->share->buffers.find(bound_id);
    if (it == ctx->share->buffers.end() || !it->second.mapped) return GL_TRUE;
    auto& bo = it->second;
    if ((bo.map_access & GL_MAP_WRITE_BIT) && !(bo.map_access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_BUFFER_SUB_DATA);
        cw.u32(target);
        cw.u32(bo.map_offset);
        cw.bytes(bo.map_shadow.data(), bo.map_length);
    }
    bo.mapped = false;
    bo.map_shadow.clear();
    return GL_TRUE;
}

// =============================================================================
// Textures & Samplers
// =============================================================================
GL_EXPORT void glGenTextures(GLsizei n, GLuint* textures) {
    PASSTHROUGH_VOID(glGenTextures, (GLsizei, GLuint*), n, textures)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !textures) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GEN_TEXTURES);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) {
        textures[i] = ctx->share->allocId();
        cw.u32(textures[i]);
    }
}

GL_EXPORT void glDeleteTextures(GLsizei n, const GLuint* textures) {
    PASSTHROUGH_VOID(glDeleteTextures, (GLsizei, const GLuint*), n, textures)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !textures) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_TEXTURES);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) cw.u32(textures[i]);
}

GL_EXPORT void glActiveTexture(GLenum texture) {
    PASSTHROUGH_VOID(glActiveTexture, (GLenum), texture)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    uint32_t unit = (texture >= GL_TEXTURE0) ? (texture - GL_TEXTURE0) : 0;
    if (unit < 32 && ctx->active_tex_unit == unit) return;
    if (unit < 32) ctx->active_tex_unit = unit;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_ACTIVE_TEXTURE);
    cw.u32(texture);
}

GL_EXPORT void glBindTexture(GLenum target, GLuint texture) {
    PASSTHROUGH_VOID(glBindTexture, (GLenum, GLuint), target, texture)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    uint32_t u = ctx->active_tex_unit < 32 ? ctx->active_tex_unit : 0;
    if (target == GL_TEXTURE_2D) ctx->bound_tex_2d[u] = texture;
    else if (target == GL_TEXTURE_CUBE_MAP) ctx->bound_tex_cube[u] = texture;
    else if (target == GL_TEXTURE_3D) ctx->bound_tex_3d[u] = texture;
    else if (target == GL_TEXTURE_2D_ARRAY) ctx->bound_tex_2d_array[u] = texture;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_TEXTURE);
    cw.u32(target);
    cw.u32(texture);
}

GL_EXPORT void glPixelStorei(GLenum pname, GLint param) {
    PASSTHROUGH_VOID(glPixelStorei, (GLenum, GLint), pname, param)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (pname == GL_UNPACK_ALIGNMENT) ctx->unpack_alignment = param;
    else if (pname == GL_UNPACK_ROW_LENGTH) ctx->unpack_row_length = param;
    else if (pname == GL_UNPACK_SKIP_PIXELS) ctx->unpack_skip_pixels = param;
    else if (pname == GL_UNPACK_SKIP_ROWS) ctx->unpack_skip_rows = param;
    else if (pname == GL_PACK_ALIGNMENT) ctx->pack_alignment = param;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_PIXEL_STORE_I);
    cw.u32(pname);
    cw.i32(param);
}

GL_EXPORT void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                            GLsizei height, GLint border, GLenum format, GLenum type,
                            const void* pixels) {
    PASSTHROUGH_VOID(glTexImage2D,
                     (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*),
                     target, level, internalformat, width, height, border, format, type, pixels)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    size_t sz = (pixels && ctx->pixel_unpack_buffer == 0)
                    ? gles::computeTexImageBytes(width, height, format, type,
                                                 ctx->unpack_alignment, ctx->unpack_row_length)
                    : 0;
    uint64_t blob_hash = 0;
    const bool use_blob_ref = (ctx->pixel_unpack_buffer == 0 && pixels && sz >= 4096)
                                  ? prepareBlobRef(ctx, pixels, static_cast<uint32_t>(sz), blob_hash)
                                  : false;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_TEX_IMAGE_2D);
    cw.u32(target);
    cw.i32(level);
    cw.i32(internalformat);
    cw.i32(width);
    cw.i32(height);
    cw.i32(border);
    cw.u32(format);
    cw.u32(type);
    if (ctx->pixel_unpack_buffer != 0) {
        cw.u8(2);  // PBO offset
        cw.u32(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pixels)));
    } else if (use_blob_ref) {
        cw.u8(1);  // blob hash ref (OP_BLOB_PUT already emitted before OP_TEX_IMAGE_2D)
        cw.u64(blob_hash);
    } else if (pixels && sz > 0) {
        cw.u8(0);
        cw.bytes(pixels, static_cast<uint32_t>(sz));
    } else {
        cw.u8(0);
        cw.u32(0);
    }
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                               GLsizei width, GLsizei height, GLenum format, GLenum type,
                               const void* pixels) {
    PASSTHROUGH_VOID(glTexSubImage2D,
                     (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*),
                     target, level, xoffset, yoffset, width, height, format, type, pixels)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    size_t sz = (pixels && ctx->pixel_unpack_buffer == 0)
                    ? gles::computeTexImageBytes(width, height, format, type,
                                                 ctx->unpack_alignment, ctx->unpack_row_length)
                    : 0;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_TEX_SUB_IMAGE_2D);
    cw.u32(target);
    cw.i32(level);
    cw.i32(xoffset);
    cw.i32(yoffset);
    cw.i32(width);
    cw.i32(height);
    cw.u32(format);
    cw.u32(type);
    if (ctx->pixel_unpack_buffer != 0) {
        cw.u8(2);
        cw.u32(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pixels)));
    } else if (pixels && sz > 0) {
        cw.u8(0);
        cw.bytes(pixels, static_cast<uint32_t>(sz));
    } else {
        cw.u8(0);
        cw.u32(0);
    }
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat,
                              GLsizei width, GLsizei height) {
    PASSTHROUGH_VOID(glTexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei),
                     target, levels, internalformat, width, height)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_TEX_STORAGE_2D);
    cw.u32(target);
    cw.i32(levels);
    cw.u32(internalformat);
    cw.i32(width);
    cw.i32(height);
}

GL_EXPORT void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                                      GLsizei width, GLsizei height, GLint border,
                                      GLsizei imageSize, const void* data) {
    PASSTHROUGH_VOID(glCompressedTexImage2D,
                     (GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*),
                     target, level, internalformat, width, height, border, imageSize, data)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COMPRESSED_TEX_IMAGE_2D);
    cw.u32(target);
    cw.i32(level);
    cw.u32(internalformat);
    cw.i32(width);
    cw.i32(height);
    cw.i32(border);
    cw.bytes(data, (data && imageSize > 0) ? static_cast<uint32_t>(imageSize) : 0);
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                         GLsizei width, GLsizei height, GLenum format,
                                         GLsizei imageSize, const void* data) {
    PASSTHROUGH_VOID(glCompressedTexSubImage2D,
                     (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void*),
                     target, level, xoffset, yoffset, width, height, format, imageSize, data)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COMPRESSED_TEX_SUB_IMAGE_2D);
    cw.u32(target);
    cw.i32(level);
    cw.i32(xoffset);
    cw.i32(yoffset);
    cw.i32(width);
    cw.i32(height);
    cw.u32(format);
    cw.bytes(data, (data && imageSize > 0) ? static_cast<uint32_t>(imageSize) : 0);
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glTexParameteri(GLenum target, GLenum pname, GLint param) {
    PASSTHROUGH_VOID(glTexParameteri, (GLenum, GLenum, GLint), target, pname, param)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_TEX_PARAMETER_I);
    cw.u32(target);
    cw.u32(pname);
    cw.i32(param);
}

GL_EXPORT void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    PASSTHROUGH_VOID(glTexParameterf, (GLenum, GLenum, GLfloat), target, pname, param)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_TEX_PARAMETER_F);
    cw.u32(target);
    cw.u32(pname);
    cw.f32(param);
}

GL_EXPORT void glGenerateMipmap(GLenum target) {
    PASSTHROUGH_VOID(glGenerateMipmap, (GLenum), target)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GENERATE_MIPMAP);
    cw.u32(target);
}

GL_EXPORT void glCopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y,
                                GLsizei width, GLsizei height, GLint border) {
    PASSTHROUGH_VOID(glCopyTexImage2D,
                     (GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint),
                     target, level, internalformat, x, y, width, height, border)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COPY_TEX_IMAGE_2D);
    cw.u32(target); cw.i32(level); cw.u32(internalformat);
    cw.i32(x); cw.i32(y); cw.i32(width); cw.i32(height); cw.i32(border);
}

GL_EXPORT void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                   GLint x, GLint y, GLsizei width, GLsizei height) {
    PASSTHROUGH_VOID(glCopyTexSubImage2D,
                     (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei),
                     target, level, xoffset, yoffset, x, y, width, height)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COPY_TEX_SUB_IMAGE_2D);
    cw.u32(target); cw.i32(level); cw.i32(xoffset); cw.i32(yoffset);
    cw.i32(x); cw.i32(y); cw.i32(width); cw.i32(height);
}

GL_EXPORT void glGenSamplers(GLsizei count, GLuint* samplers) {
    PASSTHROUGH_VOID(glGenSamplers, (GLsizei, GLuint*), count, samplers)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || count <= 0 || !samplers) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GEN_SAMPLERS);
    cw.u32(static_cast<uint32_t>(count));
    for (GLsizei i = 0; i < count; ++i) { samplers[i] = ctx->share->allocId(); cw.u32(samplers[i]); }
}

GL_EXPORT void glDeleteSamplers(GLsizei count, const GLuint* samplers) {
    PASSTHROUGH_VOID(glDeleteSamplers, (GLsizei, const GLuint*), count, samplers)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || count <= 0 || !samplers) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_SAMPLERS);
    cw.u32(static_cast<uint32_t>(count));
    for (GLsizei i = 0; i < count; ++i) cw.u32(samplers[i]);
}

GL_EXPORT void glBindSampler(GLuint unit, GLuint sampler) {
    PASSTHROUGH_VOID(glBindSampler, (GLuint, GLuint), unit, sampler)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_SAMPLER);
    cw.u32(unit);
    cw.u32(sampler);
}

GL_EXPORT void glSamplerParameteri(GLuint sampler, GLenum pname, GLint param) {
    PASSTHROUGH_VOID(glSamplerParameteri, (GLuint, GLenum, GLint), sampler, pname, param)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_SAMPLER_PARAMETER_I);
    cw.u32(sampler); cw.u32(pname); cw.i32(param);
}

GL_EXPORT void glSamplerParameterf(GLuint sampler, GLenum pname, GLfloat param) {
    PASSTHROUGH_VOID(glSamplerParameterf, (GLuint, GLenum, GLfloat), sampler, pname, param)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_SAMPLER_PARAMETER_F);
    cw.u32(sampler); cw.u32(pname); cw.f32(param);
}

// =============================================================================
// Framebuffers, Renderbuffers & VAOs
// =============================================================================
GL_EXPORT void glGenFramebuffers(GLsizei n, GLuint* fbs) {
    PASSTHROUGH_VOID(glGenFramebuffers, (GLsizei, GLuint*), n, fbs)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !fbs) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GEN_FRAMEBUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) { fbs[i] = ctx->share->allocId(); cw.u32(fbs[i]); }
}

GL_EXPORT void glDeleteFramebuffers(GLsizei n, const GLuint* fbs) {
    PASSTHROUGH_VOID(glDeleteFramebuffers, (GLsizei, const GLuint*), n, fbs)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !fbs) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_FRAMEBUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) cw.u32(fbs[i]);
}

GL_EXPORT void glBindFramebuffer(GLenum target, GLuint fb) {
    PASSTHROUGH_VOID(glBindFramebuffer, (GLenum, GLuint), target, fb)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (target == GL_FRAMEBUFFER) {
        if (ctx->draw_fbo == fb && ctx->read_fbo == fb) return;
        ctx->draw_fbo = fb;
        ctx->read_fbo = fb;
    } else if (target == GL_DRAW_FRAMEBUFFER) {
        ctx->draw_fbo = fb;
    } else if (target == GL_READ_FRAMEBUFFER) {
        ctx->read_fbo = fb;
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_FRAMEBUFFER);
    cw.u32(target);
    cw.u32(fb);
}

GL_EXPORT GLenum glCheckFramebufferStatus(GLenum target) {
    PASSTHROUGH_RET(GLenum, GL_FRAMEBUFFER_COMPLETE, glCheckFramebufferStatus, (GLenum), target)
    (void)target;
    return GL_FRAMEBUFFER_COMPLETE;
}

GL_EXPORT void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget,
                                      GLuint texture, GLint level) {
    PASSTHROUGH_VOID(glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint),
                     target, attachment, textarget, texture, level)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_FRAMEBUFFER_TEXTURE_2D);
    cw.u32(target); cw.u32(attachment); cw.u32(textarget); cw.u32(texture); cw.i32(level);
}

GL_EXPORT void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb) {
    PASSTHROUGH_VOID(glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint),
                     target, attachment, rbtarget, rb)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_FRAMEBUFFER_RENDERBUFFER);
    cw.u32(target); cw.u32(attachment); cw.u32(rbtarget); cw.u32(rb);
}

GL_EXPORT void glDrawBuffers(GLsizei n, const GLenum* bufs) {
    PASSTHROUGH_VOID(glDrawBuffers, (GLsizei, const GLenum*), n, bufs)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !bufs) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DRAW_BUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) cw.u32(bufs[i]);
}

GL_EXPORT void glReadBuffer(GLenum src) {
    PASSTHROUGH_VOID(glReadBuffer, (GLenum), src)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_READ_BUFFER);
    cw.u32(src);
}

GL_EXPORT void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1,
                                 GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                                 GLbitfield mask, GLenum filter) {
    PASSTHROUGH_VOID(glBlitFramebuffer,
                     (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum),
                     sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BLIT_FRAMEBUFFER);
    cw.i32(sx0); cw.i32(sy0); cw.i32(sx1); cw.i32(sy1);
    cw.i32(dx0); cw.i32(dy0); cw.i32(dx1); cw.i32(dy1);
    cw.u32(mask); cw.u32(filter);
}

GL_EXPORT void glInvalidateFramebuffer(GLenum target, GLsizei numAttachments,
                                       const GLenum* attachments) {
    PASSTHROUGH_VOID(glInvalidateFramebuffer, (GLenum, GLsizei, const GLenum*),
                     target, numAttachments, attachments)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || numAttachments <= 0 || !attachments) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_INVALIDATE_FRAMEBUFFER);
    cw.u32(target);
    cw.u32(static_cast<uint32_t>(numAttachments));
    for (GLsizei i = 0; i < numAttachments; ++i) cw.u32(attachments[i]);
}

GL_EXPORT void glGenRenderbuffers(GLsizei n, GLuint* rbs) {
    PASSTHROUGH_VOID(glGenRenderbuffers, (GLsizei, GLuint*), n, rbs)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !rbs) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GEN_RENDERBUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) { rbs[i] = ctx->share->allocId(); cw.u32(rbs[i]); }
}

GL_EXPORT void glDeleteRenderbuffers(GLsizei n, const GLuint* rbs) {
    PASSTHROUGH_VOID(glDeleteRenderbuffers, (GLsizei, const GLuint*), n, rbs)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !rbs) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_RENDERBUFFERS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) cw.u32(rbs[i]);
}

GL_EXPORT void glBindRenderbuffer(GLenum target, GLuint rb) {
    PASSTHROUGH_VOID(glBindRenderbuffer, (GLenum, GLuint), target, rb)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    ctx->bound_rbo = rb;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_RENDERBUFFER);
    cw.u32(target); cw.u32(rb);
}

GL_EXPORT void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei w, GLsizei h) {
    PASSTHROUGH_VOID(glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei),
                     target, internalformat, w, h)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_RENDERBUFFER_STORAGE);
    cw.u32(target); cw.u32(internalformat); cw.i32(w); cw.i32(h);
}

GL_EXPORT void glRenderbufferStorageMultisample(GLenum target, GLsizei samples,
                                                GLenum internalformat, GLsizei w, GLsizei h) {
    PASSTHROUGH_VOID(glRenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei),
                     target, samples, internalformat, w, h)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_RENDERBUFFER_STORAGE_MULTISAMPLE);
    cw.u32(target); cw.i32(samples); cw.u32(internalformat); cw.i32(w); cw.i32(h);
}

GL_EXPORT void glGenVertexArrays(GLsizei n, GLuint* arrays) {
    PASSTHROUGH_VOID(glGenVertexArrays, (GLsizei, GLuint*), n, arrays)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !arrays) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_GEN_VERTEX_ARRAYS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) { arrays[i] = ctx->share->allocId(); cw.u32(arrays[i]); }
}

GL_EXPORT void glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
    PASSTHROUGH_VOID(glDeleteVertexArrays, (GLsizei, const GLuint*), n, arrays)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || n <= 0 || !arrays) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DELETE_VERTEX_ARRAYS);
    cw.u32(static_cast<uint32_t>(n));
    for (GLsizei i = 0; i < n; ++i) {
        ctx->vaos.erase(arrays[i]);
        cw.u32(arrays[i]);
    }
}

GL_EXPORT void glBindVertexArray(GLuint array) {
    PASSTHROUGH_VOID(glBindVertexArray, (GLuint), array)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    if (ctx->current_vao == array) return;
    ctx->current_vao = array;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BIND_VERTEX_ARRAY);
    cw.u32(array);
}

// =============================================================================
// Vertex Attributes
// =============================================================================
GL_EXPORT void glEnableVertexAttribArray(GLuint index) {
    PASSTHROUGH_VOID(glEnableVertexAttribArray, (GLuint), index)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || index >= 16) return;
    ctx->activeVao().attribs[index].enabled = true;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_ENABLE_VERTEX_ATTRIB_ARRAY);
    cw.u32(index);
}

GL_EXPORT void glDisableVertexAttribArray(GLuint index) {
    PASSTHROUGH_VOID(glDisableVertexAttribArray, (GLuint), index)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || index >= 16) return;
    ctx->activeVao().attribs[index].enabled = false;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DISABLE_VERTEX_ATTRIB_ARRAY);
    cw.u32(index);
}

GL_EXPORT void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                                     GLsizei stride, const void* pointer) {
    PASSTHROUGH_VOID(glVertexAttribPointer,
                     (GLuint, GLint, GLenum, GLboolean, GLsizei, const void*),
                     index, size, type, normalized, stride, pointer)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || index >= 16) return;
    auto& a = ctx->activeVao().attribs[index];
    a.size = size;
    a.type = type;
    a.normalized = (normalized != GL_FALSE);
    a.is_integer = false;
    a.stride = stride;
    a.buffer_id = ctx->array_buffer;
    a.client_ptr = (ctx->array_buffer == 0) ? pointer : nullptr;
    a.offset = (ctx->array_buffer != 0) ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pointer)) : 0;

    if (ctx->array_buffer != 0) {
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_VERTEX_ATTRIB_POINTER);
        cw.u32(index); cw.i32(size); cw.u32(type); cw.u8(normalized ? 1 : 0);
        cw.i32(stride); cw.u32(static_cast<uint32_t>(a.offset));
    }
}

GL_EXPORT void glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride,
                                      const void* pointer) {
    PASSTHROUGH_VOID(glVertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void*),
                     index, size, type, stride, pointer)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || index >= 16) return;
    auto& a = ctx->activeVao().attribs[index];
    a.size = size; a.type = type; a.is_integer = true; a.stride = stride;
    a.buffer_id = ctx->array_buffer;
    a.client_ptr = (ctx->array_buffer == 0) ? pointer : nullptr;
    a.offset = (ctx->array_buffer != 0) ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pointer)) : 0;
    if (ctx->array_buffer != 0) {
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_VERTEX_ATTRIB_IPOINTER);
        cw.u32(index); cw.i32(size); cw.u32(type);
        cw.i32(stride); cw.u32(static_cast<uint32_t>(a.offset));
    }
}

GL_EXPORT void glVertexAttribDivisor(GLuint index, GLuint divisor) {
    PASSTHROUGH_VOID(glVertexAttribDivisor, (GLuint, GLuint), index, divisor)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || index >= 16) return;
    ctx->activeVao().attribs[index].divisor = divisor;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_VERTEX_ATTRIB_DIVISOR);
    cw.u32(index); cw.u32(divisor);
}

GL_EXPORT void glVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    PASSTHROUGH_VOID(glVertexAttrib4f, (GLuint, GLfloat, GLfloat, GLfloat, GLfloat), index, x, y, z, w)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_VERTEX_ATTRIB_4F);
    cw.u32(index); cw.f32(x); cw.f32(y); cw.f32(z); cw.f32(w);
}

// =============================================================================
// Pipeline State
// =============================================================================
GL_EXPORT void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    PASSTHROUGH_VOID(glViewport, (GLint, GLint, GLsizei, GLsizei), x, y, w, h)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    ctx->viewport[0] = x; ctx->viewport[1] = y; ctx->viewport[2] = w; ctx->viewport[3] = h;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_VIEWPORT); cw.i32(x); cw.i32(y); cw.i32(w); cw.i32(h);
}

GL_EXPORT void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    PASSTHROUGH_VOID(glScissor, (GLint, GLint, GLsizei, GLsizei), x, y, w, h)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    ctx->scissor[0] = x; ctx->scissor[1] = y; ctx->scissor[2] = w; ctx->scissor[3] = h;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_SCISSOR); cw.i32(x); cw.i32(y); cw.i32(w); cw.i32(h);
}

GL_EXPORT void glEnable(GLenum cap) {
    PASSTHROUGH_VOID(glEnable, (GLenum), cap)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_ENABLE); cw.u32(cap);
}

GL_EXPORT void glDisable(GLenum cap) {
    PASSTHROUGH_VOID(glDisable, (GLenum), cap)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DISABLE); cw.u32(cap);
}

GL_EXPORT void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    PASSTHROUGH_VOID(glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat), r, g, b, a)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CLEAR_COLOR); cw.f32(r); cw.f32(g); cw.f32(b); cw.f32(a);
}

GL_EXPORT void glClearDepthf(GLfloat d) {
    PASSTHROUGH_VOID(glClearDepthf, (GLfloat), d)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CLEAR_DEPTHF); cw.f32(d);
}

GL_EXPORT void glClearStencil(GLint s) {
    PASSTHROUGH_VOID(glClearStencil, (GLint), s)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CLEAR_STENCIL); cw.i32(s);
}

GL_EXPORT void glClear(GLbitfield mask) {
    PASSTHROUGH_VOID(glClear, (GLbitfield), mask)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CLEAR); cw.u32(mask);
}

GL_EXPORT void glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat* value) {
    PASSTHROUGH_VOID(glClearBufferfv, (GLenum, GLint, const GLfloat*), buffer, drawbuffer, value)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || !value) return;
    const int n = (buffer == GL_COLOR) ? 4 : 1;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CLEAR_BUFFER_FV); cw.u32(buffer); cw.i32(drawbuffer); cw.u32(n);
    cw.raw(value, static_cast<size_t>(n) * sizeof(float));
}

GL_EXPORT void glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) {
    PASSTHROUGH_VOID(glClearBufferfi, (GLenum, GLint, GLfloat, GLint), buffer, drawbuffer, depth, stencil)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CLEAR_BUFFER_FI); cw.u32(buffer); cw.i32(drawbuffer); cw.f32(depth); cw.i32(stencil);
}

GL_EXPORT void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    PASSTHROUGH_VOID(glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean), r, g, b, a)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_COLOR_MASK); cw.u8(r ? 1 : 0); cw.u8(g ? 1 : 0); cw.u8(b ? 1 : 0); cw.u8(a ? 1 : 0);
}

GL_EXPORT void glDepthMask(GLboolean flag) {
    PASSTHROUGH_VOID(glDepthMask, (GLboolean), flag)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DEPTH_MASK); cw.u8(flag ? 1 : 0);
}

GL_EXPORT void glDepthFunc(GLenum func) {
    PASSTHROUGH_VOID(glDepthFunc, (GLenum), func)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DEPTH_FUNC); cw.u32(func);
}

GL_EXPORT void glDepthRangef(GLfloat n, GLfloat f) {
    PASSTHROUGH_VOID(glDepthRangef, (GLfloat, GLfloat), n, f)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DEPTH_RANGEF); cw.f32(n); cw.f32(f);
}

GL_EXPORT void glBlendFunc(GLenum sfactor, GLenum dfactor) {
    PASSTHROUGH_VOID(glBlendFunc, (GLenum, GLenum), sfactor, dfactor)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BLEND_FUNC); cw.u32(sfactor); cw.u32(dfactor);
}

GL_EXPORT void glBlendFuncSeparate(GLenum sRGB, GLenum dRGB, GLenum sA, GLenum dA) {
    PASSTHROUGH_VOID(glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum), sRGB, dRGB, sA, dA)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BLEND_FUNC_SEPARATE); cw.u32(sRGB); cw.u32(dRGB); cw.u32(sA); cw.u32(dA);
}

GL_EXPORT void glBlendEquation(GLenum mode) {
    PASSTHROUGH_VOID(glBlendEquation, (GLenum), mode)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BLEND_EQUATION); cw.u32(mode);
}

GL_EXPORT void glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha) {
    PASSTHROUGH_VOID(glBlendEquationSeparate, (GLenum, GLenum), modeRGB, modeAlpha)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BLEND_EQUATION_SEPARATE); cw.u32(modeRGB); cw.u32(modeAlpha);
}

GL_EXPORT void glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    PASSTHROUGH_VOID(glBlendColor, (GLfloat, GLfloat, GLfloat, GLfloat), r, g, b, a)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_BLEND_COLOR); cw.f32(r); cw.f32(g); cw.f32(b); cw.f32(a);
}

GL_EXPORT void glCullFace(GLenum mode) {
    PASSTHROUGH_VOID(glCullFace, (GLenum), mode)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CULL_FACE); cw.u32(mode);
}

GL_EXPORT void glFrontFace(GLenum mode) {
    PASSTHROUGH_VOID(glFrontFace, (GLenum), mode)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_FRONT_FACE); cw.u32(mode);
}

GL_EXPORT void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
    PASSTHROUGH_VOID(glStencilFunc, (GLenum, GLint, GLuint), func, ref, mask)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_STENCIL_FUNC); cw.u32(func); cw.i32(ref); cw.u32(mask);
}

GL_EXPORT void glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask) {
    PASSTHROUGH_VOID(glStencilFuncSeparate, (GLenum, GLenum, GLint, GLuint), face, func, ref, mask)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_STENCIL_FUNC_SEPARATE); cw.u32(face); cw.u32(func); cw.i32(ref); cw.u32(mask);
}

GL_EXPORT void glStencilOp(GLenum fail, GLenum zfail, GLenum zpass) {
    PASSTHROUGH_VOID(glStencilOp, (GLenum, GLenum, GLenum), fail, zfail, zpass)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_STENCIL_OP); cw.u32(fail); cw.u32(zfail); cw.u32(zpass);
}

GL_EXPORT void glStencilOpSeparate(GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass) {
    PASSTHROUGH_VOID(glStencilOpSeparate, (GLenum, GLenum, GLenum, GLenum), face, sfail, dpfail, dppass)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_STENCIL_OP_SEPARATE); cw.u32(face); cw.u32(sfail); cw.u32(dpfail); cw.u32(dppass);
}

GL_EXPORT void glStencilMask(GLuint mask) {
    PASSTHROUGH_VOID(glStencilMask, (GLuint), mask)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_STENCIL_MASK); cw.u32(mask);
}

GL_EXPORT void glStencilMaskSeparate(GLenum face, GLuint mask) {
    PASSTHROUGH_VOID(glStencilMaskSeparate, (GLenum, GLuint), face, mask)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_STENCIL_MASK_SEPARATE); cw.u32(face); cw.u32(mask);
}

GL_EXPORT void glPolygonOffset(GLfloat factor, GLfloat units) {
    PASSTHROUGH_VOID(glPolygonOffset, (GLfloat, GLfloat), factor, units)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_POLYGON_OFFSET); cw.f32(factor); cw.f32(units);
}

GL_EXPORT void glLineWidth(GLfloat width) {
    PASSTHROUGH_VOID(glLineWidth, (GLfloat), width)
    auto* ctx = gles::getCurrentContext();
    if (!ctx) return;
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_LINE_WIDTH); cw.f32(width);
}

// =============================================================================
// Draw Calls (with automatic client-side vertex/index array upload)
// =============================================================================
GL_EXPORT void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    PASSTHROUGH_VOID(glDrawArrays, (GLenum, GLint, GLsizei), mode, first, count)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || count <= 0) return;
    uploadClientVertexArrays(ctx, static_cast<uint32_t>(first + count));
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DRAW_ARRAYS); cw.u32(mode); cw.i32(first); cw.i32(count);
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    PASSTHROUGH_VOID(glDrawElements, (GLenum, GLsizei, GLenum, const void*), mode, count, type, indices)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || count <= 0) return;
    auto& vao = ctx->activeVao();
    uint32_t byte_offset = 0;
    if (vao.element_array_buffer == 0 && indices != nullptr) {
        // Upload client-side index array to browser scratch IBO
        const uint32_t max_v = computeMaxIndex(count, type, indices);
        uploadClientVertexArrays(ctx, max_v);
        const size_t idx_bytes = static_cast<size_t>(count) * gles::glTypeSize(type);
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_UPLOAD_SCRATCH_IBO);
        cw.bytes(indices, static_cast<uint32_t>(idx_bytes));
        byte_offset = 0;
    } else {
        byte_offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(indices));
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DRAW_ELEMENTS);
    cw.u32(mode); cw.i32(count); cw.u32(type); cw.u32(byte_offset);
    cw.u8((vao.element_array_buffer == 0 && indices != nullptr) ? 1 : 0);
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount) {
    PASSTHROUGH_VOID(glDrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei),
                     mode, first, count, instancecount)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || count <= 0 || instancecount <= 0) return;
    uploadClientVertexArrays(ctx, static_cast<uint32_t>(first + count));
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DRAW_ARRAYS_INSTANCED);
    cw.u32(mode); cw.i32(first); cw.i32(count); cw.i32(instancecount);
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type,
                                       const void* indices, GLsizei instancecount) {
    PASSTHROUGH_VOID(glDrawElementsInstanced, (GLenum, GLsizei, GLenum, const void*, GLsizei),
                     mode, count, type, indices, instancecount)
    auto* ctx = gles::getCurrentContext();
    if (!ctx || count <= 0 || instancecount <= 0) return;
    auto& vao = ctx->activeVao();
    uint32_t byte_offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(indices));
    if (vao.element_array_buffer == 0 && indices != nullptr) {
        uploadClientVertexArrays(ctx, computeMaxIndex(count, type, indices));
        const size_t idx_bytes = static_cast<size_t>(count) * gles::glTypeSize(type);
        gles::CmdWriter cw(ctx->cmd_buf);
        cw.op(gles::OP_UPLOAD_SCRATCH_IBO);
        cw.bytes(indices, static_cast<uint32_t>(idx_bytes));
        byte_offset = 0;
    }
    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_DRAW_ELEMENTS_INSTANCED);
    cw.u32(mode); cw.i32(count); cw.u32(type); cw.u32(byte_offset); cw.i32(instancecount);
    cw.u8((vao.element_array_buffer == 0 && indices != nullptr) ? 1 : 0);
    ctx->flushIfLarge(gles::getTransport());
}

GL_EXPORT void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count,
                                   GLenum type, const void* indices) {
    PASSTHROUGH_VOID(glDrawRangeElements, (GLenum, GLuint, GLuint, GLsizei, GLenum, const void*),
                     mode, start, end, count, type, indices)
    (void)start; (void)end;
    glDrawElements(mode, count, type, indices);
}

// =============================================================================
// Sync / Flush / Diagnostics (No silent SwiftShader fallback)
// =============================================================================
GL_EXPORT void glFlush(void) {
    PASSTHROUGH_VOID(glFlush, (void))
    auto* ctx = gles::getCurrentContext();
    if (ctx && !ctx->cmd_buf.empty()) {
        gles::getTransport().sendCommandBatch(ctx->id, ctx->frame_seq, false, ctx->cmd_buf);
        ctx->cmd_buf.clear();
    }
}

GL_EXPORT void glFinish(void) { glFlush(); }

GL_EXPORT GLsync glFenceSync(GLenum condition, GLbitfield flags) {
    PASSTHROUGH_RET(GLsync, nullptr, glFenceSync, (GLenum, GLbitfield), condition, flags)
    (void)condition; (void)flags;
    // Flush shared-context uploads (meshes, EBOs, textures, shaders) before returning
    // the fence so the main render context never draws against unflushed resources.
    glFlush();
    return reinterpret_cast<GLsync>(0x4001);
}

GL_EXPORT void glDeleteSync(GLsync sync) {
    PASSTHROUGH_VOID(glDeleteSync, (GLsync), sync)
    (void)sync;
}

GL_EXPORT GLenum glClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    PASSTHROUGH_RET(GLenum, GL_ALREADY_SIGNALED, glClientWaitSync, (GLsync, GLbitfield, GLuint64),
                    sync, flags, timeout)
    (void)sync; (void)flags; (void)timeout;
    return GL_ALREADY_SIGNALED;
}

GL_EXPORT void glWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    PASSTHROUGH_VOID(glWaitSync, (GLsync, GLbitfield, GLuint64), sync, flags, timeout)
    (void)sync; (void)flags; (void)timeout;
}

GL_EXPORT void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,
                            GLenum type, void* pixels) {
    PASSTHROUGH_VOID(glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*),
                     x, y, width, height, format, type, pixels)
    gles::logDiag("glReadPixels(%d,%d %dx%d) called in pure WebGL2 offload mode (returning zeroed buffer)",
                  x, y, width, height);
    if (pixels && width > 0 && height > 0) {
        size_t sz = gles::computeTexImageBytes(width, height, format, type, 4, 0);
        std::memset(pixels, 0, sz);
    }
}

GL_EXPORT void glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES image) {
    PASSTHROUGH_VOID(glEGLImageTargetTexture2DOES, (GLenum, GLeglImageOES), target, image)
    (void)target; (void)image;
    gles::logDiag("glEGLImageTargetTexture2DOES called in pure WebGL2 offload mode (not supported)");
}
