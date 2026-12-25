// gles_relay.h
// -----------------------------------------------------------------------------
// cloudphone-ultra: Host/Agent GLES command stream multiplexer & shadow state
// tracker for Remote OpenGL ES 2.0/3.0 -> Browser WebGPU/WebGL2 offload.
//
// Responsibilities:
//   1. Listen on Unix stream socket (/data/local/tmp/gles_offload.sock, 0666)
//      for connections from offloaded Android app processes (64-bit & 32-bit).
//   2. Track persistent GPU resource commands per context in GlesStateTracker
//      so newly connected or refreshed browsers immediately receive a complete
//      Bootstrap Snapshot and resume rendering the live game.
//   3. Forward chunked binary command batches over the browser "gles"
//      WebRTC DataChannel with proper flow control, and relay browser
//      MSG_HELLO_CAPS / MSG_FRAME_ACK back to Android processes.
// -----------------------------------------------------------------------------
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gles_protocol.h"

namespace gles {

// -----------------------------------------------------------------------------
// GlesStateTracker: maintains a replayable shadow log of persistent GPU
// resource & state commands per active context for instant browser reconnect.
// -----------------------------------------------------------------------------
class GlesStateTracker {
public:
    static constexpr size_t kMaxResourceLogBytes = 1792ull * 1024 * 1024;  // 1.75 GiB textures/shaders/FBOs
    static constexpr size_t kMaxBufferShadowBytes = 256ull * 1024 * 1024;  // 256 MiB alive buffer bytes

    // Walk a raw (uncompressed) command stream batch:
    //  1. Retain persistent resource creation/texture/shader/FBO/non-zero-VAO ops in
    //     exact chronological order across all shared EGL contexts.
    //  2. Maintain exact byte-level shadows for every alive buffer (tracking
    //     OP_BUFFER_DATA, OP_BUFFER_SUB_DATA, OP_COPY_BUFFER_SUB_DATA regardless of
    //     target or usage, including GL_COPY_WRITE_BUFFER and GL_DYNAMIC_DRAW).
    //  3. Maintain exact per-program uniform values (OP_UNIFORM_*) so persistent
    //     default-block uniforms (_Color, _MainTex_ST, uvOffsetAndScale, samplers)
    //     are restored on browser connect.
    //  4. Maintain latest per-context GL pipeline state (program, textures, UBOs,
    //     VAO-0 attribs, viewport, scissor, blend, enable/disable, masks, FBO)
    //     without accumulating hundreds of thousands of redundant per-frame calls.
    void recordBatch(uint32_t context_id, const uint8_t* data, size_t len) {
        std::lock_guard<std::mutex> lk(mu_);
        CmdReader r(data, len);
        auto& ctx = ctx_states_[context_id];
        last_active_ctx_ = context_id;

        while (!r.eof()) {
            const size_t cmd_start = r.pos();
            uint16_t op_raw = 0;
            if (!r.u16(op_raw)) break;
            const auto op = static_cast<GlesOp>(op_raw);

            bool keep_in_log = false;
            if (!skipCommandPayload(r, op, keep_in_log)) break;
            const size_t cmd_end = r.pos();
            const size_t cmd_len = cmd_end - cmd_start;
            const uint8_t* args = data + cmd_start + 2;
            const size_t arg_len = (cmd_len >= 2) ? (cmd_len - 2) : 0;

            // Never erase shared resources on OP_DESTROY_CONTEXT (Unity loading
            // threads destroy their context after uploading shared assets).
            if (op == OP_DESTROY_CONTEXT) {
                continue;
            }

            // Track window surface size (ignore small 64x64 pbuffers if a real window exists)
            if (op == OP_MAKE_CURRENT && arg_len >= 12) {
                uint32_t w = 0, h = 0;
                std::memcpy(&w, args + 4, 4);
                std::memcpy(&h, args + 8, 4);
                if (w > 64 && h > 64) {
                    surface_w_ = w;
                    surface_h_ = h;
                }
                continue;
            }
            if (op == OP_SURFACE_RESIZE && arg_len >= 8) {
                uint32_t w = 0, h = 0;
                std::memcpy(&w, args, 4);
                std::memcpy(&h, args + 4, 4);
                if (w > 0 && h > 0) {
                    surface_w_ = w;
                    surface_h_ = h;
                }
                continue;
            }
            if (op == OP_SWAP_BUFFERS && arg_len >= 8) {
                uint32_t w = 0, h = 0;
                std::memcpy(&w, args, 4);
                std::memcpy(&h, args + 4, 4);
                if (w > 64 && h > 64) {
                    surface_w_ = w;
                    surface_h_ = h;
                }
                continue;
            }

            // Deduplicate OP_BLOB_PUT globally by 64-bit hash
            if (op == OP_BLOB_PUT && arg_len >= 8) {
                uint64_t h = 0;
                std::memcpy(&h, args, 8);
                if (!seen_blobs_.insert(h).second) continue;
            }

            // ---- Program & Uniform tracking ----
            if (op == OP_USE_PROGRAM && arg_len == 4) {
                std::memcpy(&ctx.current_program, args, 4);
                continue;
            }
            if (op == OP_DELETE_PROGRAM && arg_len == 4) {
                uint32_t pid = 0;
                std::memcpy(&pid, args, 4);
                program_uniforms_.erase(pid);
                if (ctx.current_program == pid) ctx.current_program = 0;
            }
            if (op >= OP_UNIFORM_1FV && op <= OP_UNIFORM_MATRIX_4FV && arg_len >= 4) {
                if (ctx.current_program != 0) {
                    int32_t loc = -1;
                    std::memcpy(&loc, args, 4);
                    if (loc >= 0) {
                        program_uniforms_[ctx.current_program][loc].assign(
                            data + cmd_start, data + cmd_end);
                    }
                }
                continue;
            }

            // ---- Buffer lifecycle & exact byte-level shadow ----
            if (op == OP_GEN_BUFFERS && arg_len >= 4) {
                uint32_t n = 0;
                std::memcpy(&n, args, 4);
                for (uint32_t i = 0; i < n && 4 + (i + 1) * 4 <= arg_len; ++i) {
                    uint32_t bid = 0;
                    std::memcpy(&bid, args + 4 + i * 4, 4);
                    if (bid) buffer_shadows_[bid];
                }
            } else if (op == OP_DELETE_BUFFERS && arg_len >= 4) {
                uint32_t n = 0;
                std::memcpy(&n, args, 4);
                for (uint32_t i = 0; i < n && 4 + (i + 1) * 4 <= arg_len; ++i) {
                    uint32_t bid = 0;
                    std::memcpy(&bid, args + 4 + i * 4, 4);
                    auto it = buffer_shadows_.find(bid);
                    if (it != buffer_shadows_.end()) {
                        buffer_shadow_bytes_ -= it->second.bytes.size();
                        buffer_shadows_.erase(it);
                    }
                }
            } else if (op == OP_BIND_BUFFER && arg_len == 8) {
                uint32_t tgt = 0, bid = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&bid, args + 4, 4);
                if (tgt == 0x8893u /* GL_ELEMENT_ARRAY_BUFFER */) {
                    if (ctx.vao == 0) {
                        ctx.vao0_ebo = bid;
                    } else {
                        // Record EBO binding for non-zero VAO in resource log
                        if (resource_log_.size() + 20 <= kMaxResourceLogBytes) {
                            CmdWriter cw(resource_log_);
                            cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(ctx.vao);
                            cw.op(OP_BIND_BUFFER); cw.u32(tgt); cw.u32(bid);
                        }
                    }
                }
                ctx.buf[tgt] = bid;
                continue;
            } else if (op == OP_BIND_BUFFER_BASE && arg_len == 12) {
                uint32_t tgt = 0, idx = 0, bid = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&idx, args + 4, 4);
                std::memcpy(&bid, args + 8, 4);
                ctx.buf[tgt] = bid;
                if (tgt == 0x8A11u /* GL_UNIFORM_BUFFER */) {
                    ctx.ubo_slots[idx] = {bid, false, 0, 0};
                }
                continue;
            } else if (op == OP_BIND_BUFFER_RANGE && arg_len == 20) {
                uint32_t tgt = 0, idx = 0, bid = 0, off = 0, sz = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&idx, args + 4, 4);
                std::memcpy(&bid, args + 8, 4);
                std::memcpy(&off, args + 12, 4);
                std::memcpy(&sz, args + 16, 4);
                ctx.buf[tgt] = bid;
                if (tgt == 0x8A11u /* GL_UNIFORM_BUFFER */) {
                    ctx.ubo_slots[idx] = {bid, true, off, sz};
                }
                continue;
            } else if (op == OP_BUFFER_DATA && arg_len >= 13) {
                uint32_t tgt = 0, sz = 0, usage = 0;
                uint8_t has_data = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&sz, args + 4, 4);
                std::memcpy(&usage, args + 8, 4);
                has_data = args[12];
                uint32_t bid = ctx.boundBuffer(tgt);
                if (bid != 0 && sz <= 64u * 1024u * 1024u) {
                    auto& bs = buffer_shadows_[bid];
                    const size_t old_sz = bs.bytes.size();
                    if (buffer_shadow_bytes_ - old_sz + sz <= kMaxBufferShadowBytes) {
                        bs.target_hint = tgt;
                        bs.usage = usage;
                        bs.allocated = true;
                        bs.bytes.resize(sz);
                        if (has_data && 13 + sz <= arg_len) {
                            if (sz > 0) std::memcpy(bs.bytes.data(), args + 13, sz);
                        } else if (sz > 0) {
                            std::memset(bs.bytes.data(), 0, sz);
                        }
                        buffer_shadow_bytes_ = buffer_shadow_bytes_ - old_sz + sz;
                    }
                }
                continue;
            } else if (op == OP_BUFFER_SUB_DATA && arg_len >= 12) {
                uint32_t tgt = 0, off = 0, sz = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&off, args + 4, 4);
                std::memcpy(&sz, args + 8, 4);
                uint32_t bid = ctx.boundBuffer(tgt);
                if (bid != 0 && sz > 0 && 12 + sz <= arg_len) {
                    auto& bs = buffer_shadows_[bid];
                    const size_t need = static_cast<size_t>(off) + sz;
                    if (need <= 64u * 1024u * 1024u) {
                        if (need > bs.bytes.size()) {
                            const size_t add = need - bs.bytes.size();
                            if (buffer_shadow_bytes_ + add <= kMaxBufferShadowBytes) {
                                bs.bytes.resize(need, 0);
                                bs.allocated = true;
                                if (bs.target_hint == 0) bs.target_hint = tgt;
                                buffer_shadow_bytes_ += add;
                            }
                        }
                        if (need <= bs.bytes.size()) {
                            std::memcpy(bs.bytes.data() + off, args + 12, sz);
                        }
                    }
                }
                continue;
            } else if (op == OP_COPY_BUFFER_SUB_DATA && arg_len == 20) {
                uint32_t rtgt = 0, wtgt = 0, roff = 0, woff = 0, sz = 0;
                std::memcpy(&rtgt, args, 4);
                std::memcpy(&wtgt, args + 4, 4);
                std::memcpy(&roff, args + 8, 4);
                std::memcpy(&woff, args + 12, 4);
                std::memcpy(&sz, args + 16, 4);
                uint32_t rbid = ctx.boundBuffer(rtgt);
                uint32_t wbid = ctx.boundBuffer(wtgt);
                auto rit = buffer_shadows_.find(rbid);
                auto wit = buffer_shadows_.find(wbid);
                if (rit != buffer_shadows_.end() && wit != buffer_shadows_.end() &&
                    static_cast<size_t>(roff) + sz <= rit->second.bytes.size() &&
                    static_cast<size_t>(woff) + sz <= wit->second.bytes.size()) {
                    std::memmove(wit->second.bytes.data() + woff,
                                 rit->second.bytes.data() + roff, sz);
                }
                continue;
            }

            // ---- Texture / Sampler / FBO / RBO / VAO binding shadows ----
            if (op == OP_ACTIVE_TEXTURE && arg_len == 4) {
                uint32_t u = 0;
                std::memcpy(&u, args, 4);
                ctx.active_tex_unit = (u >= 0x84C0u && u < 0x84C0u + 32u) ? (u - 0x84C0u) : 0;
                continue;
            }
            if (op == OP_BIND_TEXTURE && arg_len == 8) {
                uint32_t tgt = 0, tid = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&tid, args + 4, 4);
                ctx.tex[ctx.active_tex_unit][tgt] = tid;
                continue;
            }
            if (op == OP_BIND_SAMPLER && arg_len == 8) {
                uint32_t unit = 0, sid = 0;
                std::memcpy(&unit, args, 4);
                std::memcpy(&sid, args + 4, 4);
                if (unit < 32) ctx.samplers[unit] = sid;
                continue;
            }
            if (op == OP_BIND_FRAMEBUFFER && arg_len == 8) {
                uint32_t tgt = 0, fid = 0;
                std::memcpy(&tgt, args, 4);
                std::memcpy(&fid, args + 4, 4);
                if (tgt == 0x8D40u /* GL_FRAMEBUFFER */) {
                    ctx.draw_fbo = fid;
                    ctx.read_fbo = fid;
                } else if (tgt == 0x8CA9u /* GL_DRAW_FRAMEBUFFER */) {
                    ctx.draw_fbo = fid;
                } else if (tgt == 0x8CA8u /* GL_READ_FRAMEBUFFER */) {
                    ctx.read_fbo = fid;
                }
                continue;
            }
            if (op == OP_BIND_RENDERBUFFER && arg_len == 8) {
                uint32_t rid = 0;
                std::memcpy(&rid, args + 4, 4);
                ctx.rbo = rid;
                continue;
            }
            if (op == OP_BIND_VERTEX_ARRAY && arg_len == 4) {
                std::memcpy(&ctx.vao, args, 4);
                continue;
            }

            // ---- Vertex Attrib State: shadow for default VAO 0, log only for non-zero VAOs ----
            if (op == OP_ENABLE_VERTEX_ATTRIB_ARRAY && arg_len == 4) {
                uint32_t idx = 0;
                std::memcpy(&idx, args, 4);
                if (ctx.vao == 0) {
                    if (idx < 16) ctx.vao0_attribs[idx].enabled = true;
                    continue;
                }
            } else if (op == OP_DISABLE_VERTEX_ATTRIB_ARRAY && arg_len == 4) {
                uint32_t idx = 0;
                std::memcpy(&idx, args, 4);
                if (ctx.vao == 0) {
                    if (idx < 16) ctx.vao0_attribs[idx].enabled = false;
                    continue;
                }
            } else if ((op == OP_VERTEX_ATTRIB_POINTER || op == OP_VERTEX_ATTRIB_IPOINTER) && arg_len >= 20) {
                uint32_t idx = 0;
                std::memcpy(&idx, args, 4);
                if (ctx.vao == 0) {
                    if (idx < 16) {
                        ctx.vao0_attribs[idx].vbo_id = ctx.boundBuffer(0x8892u);
                        ctx.vao0_attribs[idx].ptr_cmd.assign(data + cmd_start, data + cmd_end);
                    }
                    continue;
                }
            } else if (op == OP_VERTEX_ATTRIB_DIVISOR && arg_len == 8) {
                uint32_t idx = 0, div = 0;
                std::memcpy(&idx, args, 4);
                std::memcpy(&div, args + 4, 4);
                if (ctx.vao == 0) {
                    if (idx < 16) {
                        ctx.vao0_attribs[idx].has_divisor = true;
                        ctx.vao0_attribs[idx].divisor = div;
                    }
                    continue;
                }
            } else if (op == OP_VERTEX_ATTRIB_4F && arg_len == 20) {
                uint32_t idx = 0;
                std::memcpy(&idx, args, 4);
                if (idx < 16) ctx.attrib4f[idx].assign(data + cmd_start, data + cmd_end);
                continue;
            }

            // ---- Pipeline State Shadow (latest value only, zero log bloat) ----
            if (op == OP_ENABLE && arg_len == 4) {
                uint32_t cap = 0; std::memcpy(&cap, args, 4); ctx.caps[cap] = true; continue;
            }
            if (op == OP_DISABLE && arg_len == 4) {
                uint32_t cap = 0; std::memcpy(&cap, args, 4); ctx.caps[cap] = false; continue;
            }
            if (op == OP_VIEWPORT && arg_len == 16) {
                ctx.has_viewport = true;
                std::memcpy(ctx.viewport, args, 16);
                continue;
            }
            if (op == OP_SCISSOR && arg_len == 16) {
                ctx.has_scissor = true;
                std::memcpy(ctx.scissor, args, 16);
                continue;
            }
            if (op == OP_CLEAR_COLOR && arg_len == 16) {
                ctx.has_clear_color = true;
                std::memcpy(ctx.clear_color, args, 16);
                continue;
            }
            if (op == OP_CLEAR_DEPTHF && arg_len == 4) {
                ctx.has_clear_depth = true;
                std::memcpy(&ctx.clear_depth, args, 4);
                continue;
            }
            if (op == OP_CLEAR_STENCIL && arg_len == 4) {
                ctx.has_clear_stencil = true;
                std::memcpy(&ctx.clear_stencil, args, 4);
                continue;
            }
            if (op == OP_COLOR_MASK && arg_len == 4) {
                ctx.has_color_mask = true;
                std::memcpy(ctx.color_mask, args, 4);
                continue;
            }
            if (op == OP_DEPTH_MASK && arg_len == 1) {
                ctx.has_depth_mask = true;
                ctx.depth_mask = args[0];
                continue;
            }
            if (op == OP_DEPTH_FUNC && arg_len == 4) {
                ctx.has_depth_func = true;
                std::memcpy(&ctx.depth_func, args, 4);
                continue;
            }
            if (op == OP_DEPTH_RANGEF && arg_len == 8) {
                ctx.has_depth_range = true;
                std::memcpy(ctx.depth_range, args, 8);
                continue;
            }
            if (op == OP_BLEND_FUNC && arg_len == 8) {
                uint32_t sf = 0, df = 0;
                std::memcpy(&sf, args, 4); std::memcpy(&df, args + 4, 4);
                ctx.has_blend_func = true;
                ctx.blend_func[0] = sf; ctx.blend_func[1] = df;
                ctx.blend_func[2] = sf; ctx.blend_func[3] = df;
                continue;
            }
            if (op == OP_BLEND_FUNC_SEPARATE && arg_len == 16) {
                ctx.has_blend_func = true;
                std::memcpy(ctx.blend_func, args, 16);
                continue;
            }
            if (op == OP_BLEND_EQUATION && arg_len == 4) {
                uint32_t m = 0; std::memcpy(&m, args, 4);
                ctx.has_blend_eq = true;
                ctx.blend_eq[0] = m; ctx.blend_eq[1] = m;
                continue;
            }
            if (op == OP_BLEND_EQUATION_SEPARATE && arg_len == 8) {
                ctx.has_blend_eq = true;
                std::memcpy(ctx.blend_eq, args, 8);
                continue;
            }
            if (op == OP_BLEND_COLOR && arg_len == 16) {
                ctx.has_blend_color = true;
                std::memcpy(ctx.blend_color, args, 16);
                continue;
            }
            if (op == OP_CULL_FACE && arg_len == 4) {
                ctx.has_cull_face = true;
                std::memcpy(&ctx.cull_face, args, 4);
                continue;
            }
            if (op == OP_FRONT_FACE && arg_len == 4) {
                ctx.has_front_face = true;
                std::memcpy(&ctx.front_face, args, 4);
                continue;
            }
            if (op == OP_STENCIL_FUNC && arg_len == 12) {
                ctx.stencil_cmds[0].assign(data + cmd_start, data + cmd_end);
                continue;
            }
            if (op == OP_STENCIL_FUNC_SEPARATE && arg_len == 16) {
                uint32_t face = 0; std::memcpy(&face, args, 4);
                ctx.stencil_cmds[face == 0x0405u ? 2 : 1].assign(data + cmd_start, data + cmd_end);
                continue;
            }
            if (op == OP_STENCIL_OP && arg_len == 12) {
                ctx.stencil_cmds[3].assign(data + cmd_start, data + cmd_end);
                continue;
            }
            if (op == OP_STENCIL_OP_SEPARATE && arg_len == 16) {
                uint32_t face = 0; std::memcpy(&face, args, 4);
                ctx.stencil_cmds[face == 0x0405u ? 5 : 4].assign(data + cmd_start, data + cmd_end);
                continue;
            }
            if (op == OP_STENCIL_MASK && arg_len == 4) {
                ctx.stencil_cmds[6].assign(data + cmd_start, data + cmd_end);
                continue;
            }
            if (op == OP_STENCIL_MASK_SEPARATE && arg_len == 8) {
                uint32_t face = 0; std::memcpy(&face, args, 4);
                ctx.stencil_cmds[face == 0x0405u ? 8 : 7].assign(data + cmd_start, data + cmd_end);
                continue;
            }
            if (op == OP_POLYGON_OFFSET && arg_len == 8) {
                ctx.has_polygon_offset = true;
                std::memcpy(ctx.polygon_offset, args, 8);
                continue;
            }
            if (op == OP_LINE_WIDTH && arg_len == 4) {
                ctx.has_line_width = true;
                std::memcpy(&ctx.line_width, args, 4);
                continue;
            }
            if (op == OP_PIXEL_STORE_I && arg_len == 8) {
                uint32_t pn = 0; int32_t val = 0;
                std::memcpy(&pn, args, 4); std::memcpy(&val, args + 4, 4);
                ctx.pixel_store[pn] = val;
                // Keep in resource_log_ as well so texture uploads during replay see exact unpack alignment
            }

            if (keep_in_log && cmd_len > 0) {
                if (resource_log_.size() + cmd_len + 64 <= kMaxResourceLogBytes) {
                    emitNeededBind(op, args, arg_len, ctx, resource_log_);
                    // If a texture upload reads from a PBO (mode==2), snapshot the PBO bytes inline first
                    if ((op == OP_TEX_IMAGE_2D || op == OP_TEX_SUB_IMAGE_2D) && arg_len > 32 &&
                        args[32] == 2) {
                        uint32_t pbo_id = ctx.boundBuffer(0x88ECu /* GL_PIXEL_UNPACK_BUFFER */);
                        auto pit = buffer_shadows_.find(pbo_id);
                        if (pit != buffer_shadows_.end() && pit->second.allocated) {
                            CmdWriter cw(resource_log_);
                            cw.op(OP_BIND_BUFFER); cw.u32(0x88ECu); cw.u32(pbo_id);
                            cw.op(OP_BUFFER_DATA);
                            cw.u32(0x88ECu);
                            cw.u32(static_cast<uint32_t>(pit->second.bytes.size()));
                            cw.u32(pit->second.usage);
                            cw.u8(1);
                            cw.raw(pit->second.bytes.data(), pit->second.bytes.size());
                        }
                    }
                    resource_log_.insert(resource_log_.end(), data + cmd_start, data + cmd_end);
                    // Unbind PBO after PBO texture upload so later inline uploads aren't affected
                    if ((op == OP_TEX_IMAGE_2D || op == OP_TEX_SUB_IMAGE_2D) && arg_len > 32 &&
                        args[32] == 2) {
                        CmdWriter cw(resource_log_);
                        cw.op(OP_BIND_BUFFER); cw.u32(0x88ECu); cw.u32(0);
                    }
                }
            }
        }
    }

    void removeContext(uint32_t context_id) {
        std::lock_guard<std::mutex> lk(mu_);
        ctx_states_.erase(context_id);
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        resource_log_.clear();
        seen_blobs_.clear();
        buffer_shadows_.clear();
        buffer_shadow_bytes_ = 0;
        program_uniforms_.clear();
        ctx_states_.clear();
        last_active_ctx_ = 0;
        surface_w_ = 0;
        surface_h_ = 0;
    }

    // Build a single uncompressed bootstrap command stream containing:
    //   1. Chronological resource creation/upload log (shaders, programs, textures, FBOs, RBOs, VAOs)
    //   2. Exact latest contents of every alive buffer (VBOs, IBOs, UBOs, COPY_WRITE_BUFFERs)
    //   3. Exact latest persistent uniforms for every alive program
    //   4. Exact current GL pipeline state of the active render context
    std::vector<uint8_t> buildBootstrapSnapshot() const {
        std::lock_guard<std::mutex> lk(mu_);
        if (resource_log_.empty() && buffer_shadows_.empty() && program_uniforms_.empty()) {
            return {};
        }

        std::vector<uint8_t> out;
        out.reserve(resource_log_.size() + buffer_shadow_bytes_ + 16384);

        // 1. Chronological resource creation & texture/shader/FBO setup
        out.insert(out.end(), resource_log_.begin(), resource_log_.end());

        CmdWriter cw(out);

        // Ensure VAO 0 is bound before restoring buffer contents & global bindings
        cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(0);

        // 2. Restore exact latest byte contents of every alive buffer
        for (const auto& kv : buffer_shadows_) {
            const uint32_t bid = kv.first;
            const auto& bs = kv.second;
            if (!bs.allocated) continue;
            const uint32_t tgt = (bs.target_hint && bs.target_hint != 0x8893u)
                                     ? bs.target_hint
                                     : 0x8F37u /* GL_COPY_WRITE_BUFFER */;
            cw.op(OP_BIND_BUFFER); cw.u32(tgt); cw.u32(bid);
            cw.op(OP_BUFFER_DATA);
            cw.u32(tgt);
            cw.u32(static_cast<uint32_t>(bs.bytes.size()));
            cw.u32(bs.usage ? bs.usage : 0x88E4u);
            cw.u8(bs.bytes.empty() ? 0 : 1);
            if (!bs.bytes.empty()) cw.raw(bs.bytes.data(), bs.bytes.size());
        }

        // 3. Restore persistent default-block uniform values for every alive program
        for (const auto& pkv : program_uniforms_) {
            if (pkv.second.empty()) continue;
            cw.op(OP_USE_PROGRAM); cw.u32(pkv.first);
            for (const auto& ukv : pkv.second) {
                out.insert(out.end(), ukv.second.begin(), ukv.second.end());
            }
        }

        // 4. Restore latest active context's surface size & live GL pipeline state
        if (surface_w_ > 0 && surface_h_ > 0) {
            cw.op(OP_SURFACE_RESIZE); cw.u32(surface_w_); cw.u32(surface_h_);
        }

        auto cit = ctx_states_.find(last_active_ctx_);
        if (cit != ctx_states_.end()) {
            const auto& s = cit->second;

            // Texture & sampler bindings across all units
            for (uint32_t u = 0; u < 32; ++u) {
                if (!s.tex[u].empty()) {
                    cw.op(OP_ACTIVE_TEXTURE); cw.u32(0x84C0u + u);
                    for (const auto& tkv : s.tex[u]) {
                        cw.op(OP_BIND_TEXTURE); cw.u32(tkv.first); cw.u32(tkv.second);
                    }
                }
                if (s.samplers[u] != 0) {
                    cw.op(OP_BIND_SAMPLER); cw.u32(u); cw.u32(s.samplers[u]);
                }
            }
            cw.op(OP_ACTIVE_TEXTURE); cw.u32(0x84C0u + s.active_tex_unit);

            // UBO indexed bindings
            for (const auto& ukv : s.ubo_slots) {
                const auto& ubo = ukv.second;
                if (ubo.is_range) {
                    cw.op(OP_BIND_BUFFER_RANGE);
                    cw.u32(0x8A11u); cw.u32(ukv.first); cw.u32(ubo.buf_id);
                    cw.u32(ubo.offset); cw.u32(ubo.size);
                } else {
                    cw.op(OP_BIND_BUFFER_BASE);
                    cw.u32(0x8A11u); cw.u32(ukv.first); cw.u32(ubo.buf_id);
                }
            }

            // Default VAO 0 bindings & attributes
            cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(0);
            if (s.vao0_ebo != 0) {
                cw.op(OP_BIND_BUFFER); cw.u32(0x8893u); cw.u32(s.vao0_ebo);
            }
            for (uint32_t i = 0; i < 16; ++i) {
                const auto& a = s.vao0_attribs[i];
                if (!a.ptr_cmd.empty()) {
                    cw.op(OP_BIND_BUFFER); cw.u32(0x8892u); cw.u32(a.vbo_id);
                    out.insert(out.end(), a.ptr_cmd.begin(), a.ptr_cmd.end());
                }
                if (a.enabled) {
                    cw.op(OP_ENABLE_VERTEX_ATTRIB_ARRAY); cw.u32(i);
                }
                if (a.has_divisor) {
                    cw.op(OP_VERTEX_ATTRIB_DIVISOR); cw.u32(i); cw.u32(a.divisor);
                }
                if (!s.attrib4f[i].empty()) {
                    out.insert(out.end(), s.attrib4f[i].begin(), s.attrib4f[i].end());
                }
            }

            // Current buffer bindings (ARRAY_BUFFER, UNIFORM_BUFFER, COPY_WRITE_BUFFER, etc.)
            for (const auto& bkv : s.buf) {
                if (bkv.first == 0x8893u) continue;
                cw.op(OP_BIND_BUFFER); cw.u32(bkv.first); cw.u32(bkv.second);
            }

            // Active VAO, FBO, RBO, Program
            if (s.vao != 0) {
                cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(s.vao);
            }
            if (s.draw_fbo == s.read_fbo) {
                cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8D40u); cw.u32(s.draw_fbo);
            } else {
                cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8CA9u); cw.u32(s.draw_fbo);
                cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8CA8u); cw.u32(s.read_fbo);
            }
            if (s.rbo != 0) {
                cw.op(OP_BIND_RENDERBUFFER); cw.u32(0x8D41u); cw.u32(s.rbo);
            }
            cw.op(OP_USE_PROGRAM); cw.u32(s.current_program);

            // Pixel store & pipeline state
            for (const auto& pkv : s.pixel_store) {
                cw.op(OP_PIXEL_STORE_I); cw.u32(pkv.first); cw.i32(pkv.second);
            }
            for (const auto& ckv : s.caps) {
                cw.op(ckv.second ? OP_ENABLE : OP_DISABLE); cw.u32(ckv.first);
            }
            if (s.has_viewport) {
                cw.op(OP_VIEWPORT);
                for (int i = 0; i < 4; ++i) cw.i32(s.viewport[i]);
            }
            if (s.has_scissor) {
                cw.op(OP_SCISSOR);
                for (int i = 0; i < 4; ++i) cw.i32(s.scissor[i]);
            }
            if (s.has_clear_color) {
                cw.op(OP_CLEAR_COLOR);
                for (int i = 0; i < 4; ++i) cw.f32(s.clear_color[i]);
            }
            if (s.has_clear_depth) { cw.op(OP_CLEAR_DEPTHF); cw.f32(s.clear_depth); }
            if (s.has_clear_stencil) { cw.op(OP_CLEAR_STENCIL); cw.i32(s.clear_stencil); }
            if (s.has_color_mask) {
                cw.op(OP_COLOR_MASK);
                for (int i = 0; i < 4; ++i) cw.u8(s.color_mask[i]);
            }
            if (s.has_depth_mask) { cw.op(OP_DEPTH_MASK); cw.u8(s.depth_mask); }
            if (s.has_depth_func) { cw.op(OP_DEPTH_FUNC); cw.u32(s.depth_func); }
            if (s.has_depth_range) {
                cw.op(OP_DEPTH_RANGEF); cw.f32(s.depth_range[0]); cw.f32(s.depth_range[1]);
            }
            if (s.has_blend_func) {
                cw.op(OP_BLEND_FUNC_SEPARATE);
                for (int i = 0; i < 4; ++i) cw.u32(s.blend_func[i]);
            }
            if (s.has_blend_eq) {
                cw.op(OP_BLEND_EQUATION_SEPARATE);
                cw.u32(s.blend_eq[0]); cw.u32(s.blend_eq[1]);
            }
            if (s.has_blend_color) {
                cw.op(OP_BLEND_COLOR);
                for (int i = 0; i < 4; ++i) cw.f32(s.blend_color[i]);
            }
            if (s.has_cull_face) { cw.op(OP_CULL_FACE); cw.u32(s.cull_face); }
            if (s.has_front_face) { cw.op(OP_FRONT_FACE); cw.u32(s.front_face); }
            for (const auto& sc : s.stencil_cmds) {
                if (!sc.empty()) out.insert(out.end(), sc.begin(), sc.end());
            }
            if (s.has_polygon_offset) {
                cw.op(OP_POLYGON_OFFSET);
                cw.f32(s.polygon_offset[0]); cw.f32(s.polygon_offset[1]);
            }
            if (s.has_line_width) { cw.op(OP_LINE_WIDTH); cw.f32(s.line_width); }
        } else {
            cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8D40u); cw.u32(0);
            cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(0);
        }

        return out;
    }

    size_t totalBytes() const {
        std::lock_guard<std::mutex> lk(mu_);
        return resource_log_.size() + buffer_shadow_bytes_;
    }

    size_t contextCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return ctx_states_.size();
    }

private:
    struct BufferShadow {
        uint32_t target_hint = 0x8F37u;
        uint32_t usage = 0x88E4u;
        bool allocated = false;
        std::vector<uint8_t> bytes;
    };

    struct UboBind {
        uint32_t buf_id = 0;
        bool is_range = false;
        uint32_t offset = 0;
        uint32_t size = 0;
    };

    struct Vao0Attrib {
        bool enabled = false;
        uint32_t vbo_id = 0;
        std::vector<uint8_t> ptr_cmd;
        bool has_divisor = false;
        uint32_t divisor = 0;
    };

    struct ContextShadow {
        uint32_t current_program = 0;
        uint32_t active_tex_unit = 0;
        std::unordered_map<uint32_t, uint32_t> buf;
        std::unordered_map<uint32_t, uint32_t> tex[32];
        uint32_t samplers[32]{};
        std::map<uint32_t, UboBind> ubo_slots;
        uint32_t draw_fbo = 0;
        uint32_t read_fbo = 0;
        uint32_t rbo = 0;
        uint32_t vao = 0;
        uint32_t vao0_ebo = 0;
        Vao0Attrib vao0_attribs[16]{};
        std::vector<uint8_t> attrib4f[16];
        std::map<uint32_t, bool> caps;
        std::map<uint32_t, int32_t> pixel_store;
        bool has_viewport = false; int32_t viewport[4]{};
        bool has_scissor = false; int32_t scissor[4]{};
        bool has_clear_color = false; float clear_color[4]{};
        bool has_clear_depth = false; float clear_depth = 1.0f;
        bool has_clear_stencil = false; int32_t clear_stencil = 0;
        bool has_color_mask = false; uint8_t color_mask[4]{1, 1, 1, 1};
        bool has_depth_mask = false; uint8_t depth_mask = 1;
        bool has_depth_func = false; uint32_t depth_func = 0x0201u;
        bool has_depth_range = false; float depth_range[2]{0.0f, 1.0f};
        bool has_blend_func = false; uint32_t blend_func[4]{1, 0, 1, 0};
        bool has_blend_eq = false; uint32_t blend_eq[2]{0x8006u, 0x8006u};
        bool has_blend_color = false; float blend_color[4]{};
        bool has_cull_face = false; uint32_t cull_face = 0x0405u;
        bool has_front_face = false; uint32_t front_face = 0x0901u;
        std::vector<uint8_t> stencil_cmds[9];
        bool has_polygon_offset = false; float polygon_offset[2]{};
        bool has_line_width = false; float line_width = 1.0f;

        uint32_t boundBuffer(uint32_t tgt) const {
            if (tgt == 0x8893u && vao == 0) return vao0_ebo;
            auto it = buf.find(tgt);
            return it == buf.end() ? 0 : it->second;
        }
    };

    static bool skipMaybeBlob(CmdReader& r) {
        uint8_t mode = 0;
        if (!r.u8(mode)) return false;
        if (mode == 0) {
            const uint8_t* p = nullptr;
            uint32_t n = 0;
            return r.slice(p, n);
        }
        if (mode == 1) {
            uint64_t h = 0;
            return r.u64(h);
        }
        if (mode == 2) {
            uint32_t pbo_off = 0;
            return r.u32(pbo_off);
        }
        return false;
    }

    // Advances reader past one command's arguments; sets `keep = true` ONLY for
    // persistent resource creation/upload/attachment ops that belong in resource_log_.
    static bool skipCommandPayload(CmdReader& r, GlesOp op, bool& keep) {
        keep = true;
        uint32_t n = 0, u = 0;
        uint8_t b = 0;
        const uint8_t* p = nullptr;
        std::string s;

        switch (op) {
            case OP_NOP: keep = false; return true;
            case OP_CREATE_CONTEXT: return r.skip(8);
            case OP_DESTROY_CONTEXT: keep = false; return r.skip(4);
            case OP_MAKE_CURRENT: keep = false; return r.skip(12);
            case OP_SURFACE_RESIZE: keep = false; return r.skip(8);
            case OP_SWAP_BUFFERS: keep = false; return r.skip(12);

            case OP_CREATE_SHADER: return r.skip(8);
            case OP_SHADER_SOURCE: return r.u32(u) && r.str(s);
            case OP_USE_PROGRAM:
                keep = false;
                return r.skip(4);
            case OP_COMPILE_SHADER:
            case OP_DELETE_SHADER:
            case OP_CREATE_PROGRAM:
            case OP_DELETE_PROGRAM: return r.skip(4);
            case OP_ATTACH_SHADER:
            case OP_DETACH_SHADER: return r.skip(8);
            case OP_BIND_ATTRIB_LOCATION: return r.skip(8) && r.str(s);
            case OP_LINK_PROGRAM: {
                if (!r.u32(u)) return false;
                for (int table = 0; table < 3; ++table) {
                    if (!r.u32(n)) return false;
                    for (uint32_t i = 0; i < n; ++i) {
                        if (!r.str(s) || !r.skip(4)) return false;
                    }
                }
                return true;
            }

            case OP_UNIFORM_1FV:
            case OP_UNIFORM_1IV:
            case OP_UNIFORM_1UIV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(static_cast<size_t>(n) * 4);
            case OP_UNIFORM_2FV:
            case OP_UNIFORM_2IV:
            case OP_UNIFORM_2UIV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(static_cast<size_t>(n) * 8);
            case OP_UNIFORM_3FV:
            case OP_UNIFORM_3IV:
            case OP_UNIFORM_3UIV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(static_cast<size_t>(n) * 12);
            case OP_UNIFORM_4FV:
            case OP_UNIFORM_4IV:
            case OP_UNIFORM_4UIV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(static_cast<size_t>(n) * 16);
            case OP_UNIFORM_MATRIX_2FV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(1) && r.skip(static_cast<size_t>(n) * 16);
            case OP_UNIFORM_MATRIX_3FV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(1) && r.skip(static_cast<size_t>(n) * 36);
            case OP_UNIFORM_MATRIX_4FV:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(1) && r.skip(static_cast<size_t>(n) * 64);
            case OP_UNIFORM_BLOCK_BINDING: return r.skip(12);

            case OP_GEN_BUFFERS:
            case OP_DELETE_BUFFERS:
            case OP_GEN_TEXTURES:
            case OP_DELETE_TEXTURES:
            case OP_GEN_SAMPLERS:
            case OP_DELETE_SAMPLERS:
            case OP_GEN_FRAMEBUFFERS:
            case OP_DELETE_FRAMEBUFFERS:
            case OP_GEN_RENDERBUFFERS:
            case OP_DELETE_RENDERBUFFERS:
            case OP_GEN_VERTEX_ARRAYS:
            case OP_DELETE_VERTEX_ARRAYS:
            case OP_DRAW_BUFFERS:
                return r.u32(n) && r.skip(static_cast<size_t>(n) * 4);

            case OP_BIND_BUFFER:
            case OP_BIND_TEXTURE:
            case OP_BIND_SAMPLER:
            case OP_BIND_FRAMEBUFFER:
            case OP_BIND_RENDERBUFFER:
            case OP_BLEND_FUNC:
            case OP_BLEND_EQUATION_SEPARATE:
            case OP_DEPTH_RANGEF:
            case OP_POLYGON_OFFSET:
            case OP_STENCIL_MASK_SEPARATE:
                keep = false;
                return r.skip(8);
            case OP_PIXEL_STORE_I:
            case OP_VERTEX_ATTRIB_DIVISOR:
                return r.skip(8);

            case OP_BIND_BUFFER_BASE:
            case OP_STENCIL_FUNC:
            case OP_STENCIL_OP:
                keep = false;
                return r.skip(12);
            case OP_TEX_PARAMETER_I:
            case OP_TEX_PARAMETER_F:
            case OP_SAMPLER_PARAMETER_I:
            case OP_SAMPLER_PARAMETER_F:
                return r.skip(12);

            case OP_BIND_BUFFER_RANGE:
            case OP_COPY_BUFFER_SUB_DATA:
            case OP_VERTEX_ATTRIB_4F:
                keep = false;
                return r.skip(20);
            case OP_TEX_STORAGE_2D:
            case OP_FRAMEBUFFER_TEXTURE_2D:
            case OP_RENDERBUFFER_STORAGE_MULTISAMPLE:
            case OP_VERTEX_ATTRIB_IPOINTER:
                return r.skip(20);

            case OP_BUFFER_DATA: {
                keep = false;
                uint32_t sz = 0;
                if (!r.skip(4) || !r.u32(sz) || !r.skip(4) || !r.u8(b)) return false;
                return b ? r.skip(sz) : true;
            }
            case OP_BUFFER_SUB_DATA: keep = false; return r.skip(8) && r.slice(p, n);
            case OP_UPLOAD_SCRATCH_VBO:
                keep = false;
                return r.skip(18) && r.slice(p, n);
            case OP_UPLOAD_SCRATCH_IBO:
                keep = false;
                return r.slice(p, n);

            case OP_ACTIVE_TEXTURE:
            case OP_READ_BUFFER:
            case OP_ENABLE:
            case OP_DISABLE:
            case OP_CLEAR_DEPTHF:
            case OP_CLEAR_STENCIL:
            case OP_DEPTH_FUNC:
            case OP_BLEND_EQUATION:
            case OP_CULL_FACE:
            case OP_FRONT_FACE:
            case OP_STENCIL_MASK:
            case OP_LINE_WIDTH:
            case OP_BIND_VERTEX_ARRAY:
                keep = false;
                return r.skip(4);
            case OP_GENERATE_MIPMAP:
            case OP_ENABLE_VERTEX_ATTRIB_ARRAY:
            case OP_DISABLE_VERTEX_ATTRIB_ARRAY:
                return r.skip(4);

            case OP_CLEAR: keep = false; return r.skip(4);
            case OP_CLEAR_BUFFER_FV:
                keep = false;
                return r.skip(8) && r.u32(n) && r.skip(static_cast<size_t>(n) * 4);
            case OP_CLEAR_BUFFER_FI: keep = false; return r.skip(16);
            case OP_COLOR_MASK: keep = false; return r.skip(4);
            case OP_DEPTH_MASK: keep = false; return r.skip(1);

            case OP_TEX_IMAGE_2D: return r.skip(32) && skipMaybeBlob(r);
            case OP_TEX_SUB_IMAGE_2D: return r.skip(32) && skipMaybeBlob(r);
            case OP_COMPRESSED_TEX_IMAGE_2D: return r.skip(24) && r.slice(p, n);
            case OP_COMPRESSED_TEX_SUB_IMAGE_2D: return r.skip(28) && r.slice(p, n);
            case OP_COPY_TEX_IMAGE_2D:
            case OP_COPY_TEX_SUB_IMAGE_2D: keep = false; return r.skip(32);

            case OP_FRAMEBUFFER_RENDERBUFFER:
            case OP_RENDERBUFFER_STORAGE: return r.skip(16);
            case OP_VIEWPORT:
            case OP_SCISSOR:
            case OP_CLEAR_COLOR:
            case OP_BLEND_FUNC_SEPARATE:
            case OP_BLEND_COLOR:
            case OP_STENCIL_FUNC_SEPARATE:
            case OP_STENCIL_OP_SEPARATE: keep = false; return r.skip(16);

            case OP_BLIT_FRAMEBUFFER: keep = false; return r.skip(40);
            case OP_INVALIDATE_FRAMEBUFFER:
                keep = false;
                return r.skip(4) && r.u32(n) && r.skip(static_cast<size_t>(n) * 4);

            case OP_VERTEX_ATTRIB_POINTER: return r.skip(21);

            case OP_DRAW_ARRAYS: keep = false; return r.skip(12);
            case OP_DRAW_ELEMENTS: keep = false; return r.skip(17);
            case OP_DRAW_ARRAYS_INSTANCED: keep = false; return r.skip(16);
            case OP_DRAW_ELEMENTS_INSTANCED: keep = false; return r.skip(21);

            case OP_BLOB_PUT: return r.skip(8) && r.slice(p, n);

            default:
                return false;
        }
    }

    static void emitNeededBind(GlesOp op, const uint8_t* args, size_t arg_len,
                               const ContextShadow& s, std::vector<uint8_t>& out) {
        CmdWriter cw(out);
        if ((op == OP_TEX_IMAGE_2D || op == OP_TEX_SUB_IMAGE_2D ||
             op == OP_TEX_STORAGE_2D || op == OP_COMPRESSED_TEX_IMAGE_2D ||
             op == OP_COMPRESSED_TEX_SUB_IMAGE_2D || op == OP_TEX_PARAMETER_I ||
             op == OP_TEX_PARAMETER_F || op == OP_GENERATE_MIPMAP) && arg_len >= 4) {
            uint32_t tgt = 0;
            std::memcpy(&tgt, args, 4);
            uint32_t bind_tgt = (tgt >= 0x8515u && tgt <= 0x851Au) ? 0x8513u : tgt;
            const auto& unit_map = s.tex[s.active_tex_unit];
            auto it = unit_map.find(bind_tgt);
            if (it != unit_map.end()) {
                cw.op(OP_ACTIVE_TEXTURE); cw.u32(0x84C0u);
                cw.op(OP_BIND_TEXTURE); cw.u32(bind_tgt); cw.u32(it->second);
            }
        } else if ((op == OP_FRAMEBUFFER_TEXTURE_2D || op == OP_FRAMEBUFFER_RENDERBUFFER) && arg_len >= 4) {
            uint32_t tgt = 0;
            std::memcpy(&tgt, args, 4);
            uint32_t fid = (tgt == 0x8CA8u) ? s.read_fbo : s.draw_fbo;
            cw.op(OP_BIND_FRAMEBUFFER); cw.u32(tgt); cw.u32(fid);
        } else if (op == OP_DRAW_BUFFERS) {
            cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8CA9u); cw.u32(s.draw_fbo);
        } else if (op == OP_RENDERBUFFER_STORAGE || op == OP_RENDERBUFFER_STORAGE_MULTISAMPLE) {
            if (s.rbo) { cw.op(OP_BIND_RENDERBUFFER); cw.u32(0x8D41u); cw.u32(s.rbo); }
        } else if (op == OP_VERTEX_ATTRIB_POINTER || op == OP_VERTEX_ATTRIB_IPOINTER ||
                   op == OP_ENABLE_VERTEX_ATTRIB_ARRAY || op == OP_DISABLE_VERTEX_ATTRIB_ARRAY ||
                   op == OP_VERTEX_ATTRIB_DIVISOR) {
            cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(s.vao);
            uint32_t vbo = s.boundBuffer(0x8892u);
            if (vbo) { cw.op(OP_BIND_BUFFER); cw.u32(0x8892u); cw.u32(vbo); }
        }
    }

    mutable std::mutex mu_;
    std::vector<uint8_t> resource_log_;
    std::unordered_set<uint64_t> seen_blobs_;
    std::map<uint32_t, BufferShadow> buffer_shadows_;
    size_t buffer_shadow_bytes_ = 0;
    std::map<uint32_t, std::map<int32_t, std::vector<uint8_t>>> program_uniforms_;
    std::map<uint32_t, ContextShadow> ctx_states_;
    uint32_t last_active_ctx_ = 0;
    uint32_t surface_w_ = 0;
    uint32_t surface_h_ = 0;
};

// -----------------------------------------------------------------------------
// GlesRelay: Unix socket server + chunked WebRTC "gles" DataChannel forwarder
// -----------------------------------------------------------------------------
class GlesRelay {
public:
    using SendFn = std::function<bool(const uint8_t* data, size_t len)>;
    using DirectSendFn = std::function<bool(uint8_t flags, const uint8_t* data, size_t len)>;
    using BufferedFn = std::function<uint64_t()>;
    using LogFn = std::function<void(const std::string&)>;

    GlesRelay() = default;
    ~GlesRelay() { Stop(); }

    bool Start(const std::string& sock_path, LogFn logger = nullptr) {
        sock_path_ = sock_path.empty() ? kDefaultGlesSockPath : sock_path;
        logger_ = std::move(logger);

        ::unlink(sock_path_.c_str());
        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listen_fd_ < 0) return false;
        ::fcntl(listen_fd_, F_SETFD, FD_CLOEXEC);
        ::fcntl(listen_fd_, F_SETFL, ::fcntl(listen_fd_, F_GETFL, 0) | O_NONBLOCK);

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sock_path_.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        ::chmod(sock_path_.c_str(), 0666);
        if (::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        stop_.store(false);
        thread_ = std::thread([this]() { RunLoop(); });
        return true;
    }

    void Stop() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        std::lock_guard<std::mutex> lk(clients_mu_);
        for (auto& kv : clients_) ::close(kv.first);
        clients_.clear();
    }

    // Attach high-speed direct WebSocket sender (bypasses WebRTC SCTP chunking/throttling)
    void AttachDirectWs(DirectSendFn direct_fn) {
        {
            std::lock_guard<std::mutex> lk(dc_mu_);
            direct_ws_fn_ = std::move(direct_fn);
            browser_connected_.store(true, std::memory_order_release);
        }
        bootstrap_pending_.store(true, std::memory_order_release);
    }

    void DetachDirectWs() {
        std::lock_guard<std::mutex> lk(dc_mu_);
        direct_ws_fn_ = nullptr;
        if (!send_fn_) {
            browser_connected_.store(false, std::memory_order_release);
            bootstrap_pending_.store(false, std::memory_order_release);
        }
    }

    void OnRawBrowserCaps(const uint8_t* body, size_t len) {
        if (!body || len != sizeof(GlesBrowserCaps)) return;
        {
            std::lock_guard<std::mutex> lk(caps_mu_);
            std::memcpy(&caps_, body, sizeof(GlesBrowserCaps));
            has_caps_ = true;
        }
        BroadcastToApps(MSG_HELLO_CAPS, body, len);
    }

    void OnRawBrowserAck(const uint8_t* body, size_t len) {
        if (!body || len != sizeof(GlesFrameAck)) return;
        BroadcastToApps(MSG_FRAME_ACK, body, len);
    }

    void RequestBootstrap() {
        bootstrap_pending_.store(true, std::memory_order_release);
    }

    // Attach / detach browser "gles" DataChannel sender callbacks
    void AttachBrowserChannel(SendFn send_fn, BufferedFn buffered_fn) {
        bool already_ws = false;
        {
            std::lock_guard<std::mutex> lk(dc_mu_);
            send_fn_ = std::move(send_fn);
            buffered_fn_ = std::move(buffered_fn);
            browser_connected_.store(true, std::memory_order_release);
            already_ws = static_cast<bool>(direct_ws_fn_);
        }
        // Defer bootstrap to GlesRelay::RunLoop() so we NEVER block libdatachannel's IO thread!
        // Skip duplicate bootstrap when direct /ws/graphics already attached and bootstrapped.
        if (!already_ws) {
            bootstrap_pending_.store(true, std::memory_order_release);
        }
    }

    void DetachBrowserChannel() {
        std::lock_guard<std::mutex> lk(dc_mu_);
        send_fn_ = nullptr;
        buffered_fn_ = nullptr;
        if (!direct_ws_fn_) {
            browser_connected_.store(false, std::memory_order_release);
            bootstrap_pending_.store(false, std::memory_order_release);
        }
    }

    // Handle incoming message from browser "gles" DataChannel
    void OnBrowserMessage(const uint8_t* data, size_t len) {
        if (!data || len < sizeof(GlesDcChunkHeader)) return;
        GlesDcChunkHeader hdr{};
        std::memcpy(&hdr, data, sizeof(hdr));
        const uint8_t* body = data + sizeof(hdr);
        const size_t body_len = len - sizeof(hdr);

        if (hdr.type == kDcTypeHelloCaps && body_len == sizeof(GlesBrowserCaps)) {
            {
                std::lock_guard<std::mutex> lk(caps_mu_);
                std::memcpy(&caps_, body, sizeof(GlesBrowserCaps));
                has_caps_ = true;
            }
            BroadcastToApps(MSG_HELLO_CAPS, body, body_len);
        } else if (hdr.type == kDcTypeFrameAck && body_len == sizeof(GlesFrameAck)) {
            BroadcastToApps(MSG_FRAME_ACK, body, body_len);
        } else if (hdr.type == kDcTypeResyncReq) {
            bootstrap_pending_.store(true, std::memory_order_release);
        }
    }

    bool IsActive() const {
        if (!browser_connected_.load(std::memory_order_acquire)) return false;
        const uint64_t last_ms = last_swap_ms_.load(std::memory_order_acquire);
        if (last_ms == 0) return false;
        const uint64_t now_ms = NowMs();
        return (now_ms >= last_ms) && ((now_ms - last_ms) < 600);
    }

    uint64_t framesTotal() const { return frames_total_.load(std::memory_order_relaxed); }
    uint64_t bytesTotal() const { return bytes_total_.load(std::memory_order_relaxed); }
    size_t activeProcs() const {
        std::lock_guard<std::mutex> lk(clients_mu_);
        return clients_.size();
    }
    size_t stateBytes() const { return tracker_.totalBytes(); }

    void SendBootstrapToBrowser() {
        auto snap = tracker_.buildBootstrapSnapshot();
        if (snap.empty()) return;
        const uint32_t seq = tx_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
        SendChunkedToBrowser(snap.data(), snap.size(), seq, true);
    }

private:
    struct ClientConn {
        int fd = -1;
        std::string proc_name;
        std::vector<uint8_t> rx_buf;
    };

    static uint64_t NowMs() {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    void Log(const std::string& msg) {
        if (logger_) logger_(msg);
    }

    void SendToAppFd(int fd, uint16_t msg_type, const uint8_t* payload, size_t len) {
        GlesMsgHeader hdr{};
        hdr.magic = kGlesMagic;
        hdr.version = kGlesVersion;
        hdr.msg_type = msg_type;
        hdr.raw_bytes = static_cast<uint32_t>(len);
        hdr.payload_bytes = static_cast<uint32_t>(len);
        std::vector<uint8_t> pkt(sizeof(hdr) + len);
        std::memcpy(pkt.data(), &hdr, sizeof(hdr));
        if (payload && len > 0) std::memcpy(pkt.data() + sizeof(hdr), payload, len);
#ifndef MSG_NOSIGNAL
        constexpr int kSendFlags = MSG_DONTWAIT;
#else
        constexpr int kSendFlags = MSG_NOSIGNAL | MSG_DONTWAIT;
#endif
        ssize_t n = ::send(fd, pkt.data(), pkt.size(), kSendFlags);
        (void)n;
    }

    void BroadcastToApps(uint16_t msg_type, const uint8_t* payload, size_t len) {
        std::lock_guard<std::mutex> lk(clients_mu_);
        for (const auto& kv : clients_) {
            SendToAppFd(kv.first, msg_type, payload, len);
        }
    }

    void SendChunkedToBrowser(const uint8_t* raw_data, size_t raw_len, uint32_t seq,
                              bool is_bootstrap) {
        std::lock_guard<std::mutex> lk(dc_mu_);
        if (!direct_ws_fn_ && !send_fn_) return;

        // Compress with LZ4 if worthwhile
        const uint8_t* tx_ptr = raw_data;
        size_t tx_len = raw_len;
        bool use_lz4 = false;
        std::vector<uint8_t> comp;
        if (raw_len >= 512) {
            comp.resize(static_cast<size_t>(lz4Bound(static_cast<int>(raw_len))) + 4);
            uint32_t u32_len = static_cast<uint32_t>(raw_len);
            std::memcpy(comp.data(), &u32_len, 4);
            int csz = lz4Compress(raw_data, static_cast<int>(raw_len), comp.data() + 4,
                                  static_cast<int>(comp.size() - 4));
            if (csz > 0 && static_cast<size_t>(csz) + 32 < raw_len) {
                tx_ptr = comp.data();
                tx_len = static_cast<size_t>(csz) + 4;
                use_lz4 = true;
            }
        }

        // Fast path: direct binary WebSocket (full TCP/TLS line-rate, zero SCTP chunking!)
        if (direct_ws_fn_) {
            uint8_t flags = 0;
            if (use_lz4) flags |= kDcFlagLz4;
            if (is_bootstrap) flags |= kDcFlagBootstrap;
            if (direct_ws_fn_(flags, tx_ptr, tx_len)) {
                bytes_total_.fetch_add(tx_len + 2, std::memory_order_relaxed);
            }
            return;
        }

        // Non-blocking / bounded flow control so RunLoop() NEVER stalls reading the Unix socket
        if (buffered_fn_ && buffered_fn_() > (is_bootstrap ? 8u : 2u) * 1024u * 1024u) {
            return;
        }

        constexpr size_t kSctpChunk = 16 * 1024;
        size_t off = 0;
        std::vector<uint8_t> chunk;
        while (off < tx_len || (tx_len == 0 && off == 0)) {
            const size_t n = std::min<size_t>(kSctpChunk, tx_len - off);
            GlesDcChunkHeader ch{};
            ch.type = kDcTypeGlesChunk;
            ch.flags = 0;
            if (off == 0) ch.flags |= kDcFlagFirst;
            if (off + n >= tx_len) ch.flags |= kDcFlagLast;
            if (use_lz4) ch.flags |= kDcFlagLz4;
            if (is_bootstrap) ch.flags |= kDcFlagBootstrap;
            ch.seq = seq;

            chunk.resize(sizeof(ch) + n);
            std::memcpy(chunk.data(), &ch, sizeof(ch));
            if (n > 0) std::memcpy(chunk.data() + sizeof(ch), tx_ptr + off, n);
            if (!send_fn_(chunk.data(), chunk.size())) break;
            bytes_total_.fetch_add(chunk.size(), std::memory_order_relaxed);
            off += n;
            if (tx_len == 0) break;
        }
    }

    void ProcessClientRx(ClientConn& c) {
        while (c.rx_buf.size() >= sizeof(GlesMsgHeader)) {
            GlesMsgHeader hdr{};
            std::memcpy(&hdr, c.rx_buf.data(), sizeof(hdr));
            if (hdr.magic != kGlesMagic || hdr.payload_bytes > 256 * 1024 * 1024) {
                c.rx_buf.clear();
                return;
            }
            const size_t total = sizeof(hdr) + hdr.payload_bytes;
            if (c.rx_buf.size() < total) return;

            const uint8_t* payload = c.rx_buf.data() + sizeof(hdr);
            const size_t plen = hdr.payload_bytes;

            if (hdr.msg_type == MSG_PROC_HELLO) {
                CmdReader r(payload, plen);
                uint32_t pid = 0;
                std::string pname;
                if (r.u32(pid) && r.str(pname)) {
                    c.proc_name = pname;
                    Log("gles_relay: app connected: " + pname + " (pid=" + std::to_string(pid) + ")");
                }
                std::lock_guard<std::mutex> lk(caps_mu_);
                if (has_caps_) {
                    SendToAppFd(c.fd, MSG_HELLO_CAPS,
                                reinterpret_cast<const uint8_t*>(&caps_), sizeof(caps_));
                }
            } else if (hdr.msg_type == MSG_DIAGNOSTIC) {
                Log("gles_relay diag [" + c.proc_name + "]: " +
                    std::string(reinterpret_cast<const char*>(payload), plen));
            } else if (hdr.msg_type == MSG_CMD_BATCH) {
                std::vector<uint8_t> raw_storage;
                const uint8_t* raw_ptr = payload;
                size_t raw_len = plen;
                if (hdr.flags & kMsgFlagLz4) {
                    raw_storage.resize(hdr.raw_bytes);
                    int dec = lz4Decompress(payload, static_cast<int>(plen), raw_storage.data(),
                                            static_cast<int>(raw_storage.size()));
                    if (dec != static_cast<int>(hdr.raw_bytes)) {
                        Log("gles_relay: LZ4 decompress failed");
                        c.rx_buf.erase(c.rx_buf.begin(), c.rx_buf.begin() + total);
                        continue;
                    }
                    raw_ptr = raw_storage.data();
                    raw_len = raw_storage.size();
                }

                // Update shadow resource tracker (for instant browser reconnect)
                tracker_.recordBatch(hdr.context_id, raw_ptr, raw_len);

                if (hdr.flags & kMsgFlagHasSwap) {
                    last_swap_ms_.store(NowMs(), std::memory_order_release);
                    frames_total_.fetch_add(1, std::memory_order_relaxed);
                }

                if (browser_connected_.load(std::memory_order_acquire)) {
                    const uint32_t seq = tx_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
                    SendChunkedToBrowser(raw_ptr, raw_len, seq, false);
                }
            }

            c.rx_buf.erase(c.rx_buf.begin(), c.rx_buf.begin() + total);
        }
    }

    void RunLoop() {
        std::vector<uint8_t> tmp(64 * 1024);
        while (!stop_.load()) {
            if (bootstrap_pending_.exchange(false, std::memory_order_acq_rel)) {
                SendBootstrapToBrowser();
            }
            std::vector<pollfd> pfds;
            pfds.push_back({listen_fd_, POLLIN, 0});
            {
                std::lock_guard<std::mutex> lk(clients_mu_);
                for (const auto& kv : clients_) pfds.push_back({kv.first, POLLIN, 0});
            }

            int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 50);
            if (rc <= 0) continue;

            if (pfds[0].revents & POLLIN) {
                while (true) {
                    int cfd = ::accept(listen_fd_, nullptr, nullptr);
                    if (cfd < 0) break;
                    int fl = ::fcntl(cfd, F_GETFL, 0);
                    ::fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
                    std::lock_guard<std::mutex> lk(clients_mu_);
                    clients_[cfd] = ClientConn{cfd, "app", {}};
                }
            }

            for (size_t i = 1; i < pfds.size(); ++i) {
                if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                int cfd = pfds[i].fd;
                bool closed = false;
                while (true) {
                    ssize_t n = ::recv(cfd, tmp.data(), tmp.size(), 0);
                    if (n > 0) {
                        std::lock_guard<std::mutex> lk(clients_mu_);
                        auto it = clients_.find(cfd);
                        if (it != clients_.end()) {
                            it->second.rx_buf.insert(it->second.rx_buf.end(), tmp.data(),
                                                     tmp.data() + n);
                        }
                    } else if (n == 0) {
                        closed = true;
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        closed = true;
                        break;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(clients_mu_);
                    auto it = clients_.find(cfd);
                    if (it != clients_.end()) {
                        ProcessClientRx(it->second);
                        if (closed) {
                            Log("gles_relay: app disconnected: " + it->second.proc_name);
                            ::close(cfd);
                            clients_.erase(it);
                            if (clients_.empty()) {
                                tracker_.clear();
                                Log("gles_relay: all apps disconnected, cleared state tracker");
                            }
                        }
                    }
                }
            }
        }
    }

    std::string sock_path_;
    LogFn logger_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;

    mutable std::mutex clients_mu_;
    std::unordered_map<int, ClientConn> clients_;

    std::mutex caps_mu_;
    GlesBrowserCaps caps_{};
    bool has_caps_ = false;

    std::mutex dc_mu_;
    SendFn send_fn_;
    DirectSendFn direct_ws_fn_;
    BufferedFn buffered_fn_;
    std::atomic<bool> browser_connected_{false};
    std::atomic<bool> bootstrap_pending_{false};
    std::atomic<uint32_t> tx_seq_{0};

    GlesStateTracker tracker_;
    std::atomic<uint64_t> last_swap_ms_{0};
    std::atomic<uint64_t> frames_total_{0};
    std::atomic<uint64_t> bytes_total_{0};
};

}  // namespace gles
