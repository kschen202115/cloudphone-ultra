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
    static constexpr size_t kMaxContextLogBytes = 2048ull * 1024 * 1024;  // 2 GiB total cap
    static constexpr size_t kMaxBulkBlobBytes = 1792ull * 1024 * 1024;    // 1.75 GiB textures + 256 MiB reserved for shaders/programs/buffers/FBOs

    // Walk a raw (uncompressed) command stream batch and retain ONLY persistent
    // resource creation/upload commands while dropping transient per-frame
    // draws, uniforms, and redundant state/bind churn.
    void recordBatch(uint32_t context_id, const uint8_t* data, size_t len) {
        std::lock_guard<std::mutex> lk(mu_);
        CmdReader r(data, len);
        auto& ctx_log = contexts_[context_id];
        auto& binds = ctx_binds_[context_id];

        while (!r.eof()) {
            const size_t cmd_start = r.pos();
            uint16_t op_raw = 0;
            if (!r.u16(op_raw)) break;
            const auto op = static_cast<GlesOp>(op_raw);

            bool keep = false;
            if (!skipCommandPayload(r, op, keep)) break;
            const size_t cmd_end = r.pos();
            const size_t cmd_len = cmd_end - cmd_start;

            // Never erase contexts_ on OP_DESTROY_CONTEXT: shared EGL contexts
            // (Unity loading threads) create shaders/programs/textures/buffers
            // that the main render context continues using after destroy.
            if (op == OP_DESTROY_CONTEXT) {
                continue;
            }

            // Deduplicate OP_BLOB_PUT by 64-bit hash so identical assets are stored once
            if (op == OP_BLOB_PUT && cmd_len >= 10) {
                uint64_t h = 0;
                std::memcpy(&h, data + cmd_start + 2, 8);
                if (!ctx_blobs_[context_id].insert(h).second) continue;
            }

            // For per-frame dynamic/stream VBOs (Unity allocates with GL_DYNAMIC_DRAW then
            // updates via glBufferSubData every frame), keep only the 15-byte allocation header
            // (has_data=0) so bootstrap creates a properly-sized buffer without bloating RAM.
            if (op == OP_BUFFER_DATA && cmd_len >= 15) {
                uint32_t usage = 0;
                std::memcpy(&usage, data + cmd_start + 10, 4);
                if (usage == 0x88E0u /* GL_STREAM_DRAW */ || usage == 0x88E8u /* GL_DYNAMIC_DRAW */) {
                    if (ctx_log.size() + 48 <= kMaxContextLogBytes) {
                        emitNeededBind(op, data + cmd_start + 2, cmd_len - 2, binds, ctx_log);
                        ctx_log.insert(ctx_log.end(), data + cmd_start, data + cmd_start + 14);
                        ctx_log.push_back(0);  // has_data = 0 (allocate size only)
                    }
                    continue;
                }
            }

            // Record latest bindings in-memory without appending per-frame bind churn;
            // only flush the needed bind right before a persistent resource op.
            if (op == OP_BIND_BUFFER && cmd_len == 10) {
                uint32_t tgt = 0, id = 0;
                std::memcpy(&tgt, data + cmd_start + 2, 4);
                std::memcpy(&id, data + cmd_start + 6, 4);
                binds.buf[tgt] = id;
                continue;
            }
            if (op == OP_BIND_TEXTURE && cmd_len == 10) {
                uint32_t tgt = 0, id = 0;
                std::memcpy(&tgt, data + cmd_start + 2, 4);
                std::memcpy(&id, data + cmd_start + 6, 4);
                binds.tex[tgt] = id;
                continue;
            }
            if (op == OP_BIND_FRAMEBUFFER && cmd_len == 10) {
                uint32_t tgt = 0, id = 0;
                std::memcpy(&tgt, data + cmd_start + 2, 4);
                std::memcpy(&id, data + cmd_start + 6, 4);
                if (tgt == 0x8D40u /* GL_FRAMEBUFFER */) {
                    binds.fbo[0x8D40u] = id;
                    binds.fbo[0x8CA9u] = id;  // GL_DRAW_FRAMEBUFFER
                    binds.fbo[0x8CA8u] = id;  // GL_READ_FRAMEBUFFER
                } else {
                    binds.fbo[tgt] = id;
                    if (tgt == 0x8CA9u) binds.fbo[0x8D40u] = id;
                }
                continue;
            }
            if (op == OP_BIND_RENDERBUFFER && cmd_len == 10) {
                uint32_t tgt = 0, id = 0;
                std::memcpy(&tgt, data + cmd_start + 2, 4);
                std::memcpy(&id, data + cmd_start + 6, 4);
                binds.rbo = id;
                continue;
            }
            if (op == OP_BIND_VERTEX_ARRAY && cmd_len == 6) {
                uint32_t id = 0;
                std::memcpy(&id, data + cmd_start + 2, 4);
                binds.vao = id;
                continue;
            }

            if (keep && cmd_len > 0) {
                const bool is_bulk = (op == OP_BLOB_PUT || op == OP_TEX_IMAGE_2D ||
                                      op == OP_TEX_SUB_IMAGE_2D || op == OP_COMPRESSED_TEX_IMAGE_2D ||
                                      op == OP_COMPRESSED_TEX_SUB_IMAGE_2D);
                const size_t cap = is_bulk ? kMaxBulkBlobBytes : kMaxContextLogBytes;
                if (ctx_log.size() + cmd_len + 32 <= cap) {
                    emitNeededBind(op, data + cmd_start + 2, cmd_len - 2, binds, ctx_log);
                    ctx_log.insert(ctx_log.end(), data + cmd_start, data + cmd_end);
                }
            }
        }
    }

    void removeContext(uint32_t context_id) {
        std::lock_guard<std::mutex> lk(mu_);
        contexts_.erase(context_id);
        ctx_binds_.erase(context_id);
        ctx_blobs_.erase(context_id);
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        contexts_.clear();
        ctx_binds_.clear();
        ctx_blobs_.clear();
    }

    // Build a single uncompressed bootstrap command stream containing all
    // active contexts' persistent GPU state.
    std::vector<uint8_t> buildBootstrapSnapshot() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<uint8_t> out;
        size_t total = 0;
        for (const auto& kv : contexts_) total += kv.second.size();
        out.reserve(total);
        for (const auto& kv : contexts_) {
            out.insert(out.end(), kv.second.begin(), kv.second.end());
        }
        if (!out.empty()) {
            // Reset default FBO and VAO at end of bootstrap so live frames start cleanly
            CmdWriter cw(out);
            cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8D40u); cw.u32(0);
            cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(0);
        }
        return out;
    }

    size_t totalBytes() const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t total = 0;
        for (const auto& kv : contexts_) total += kv.second.size();
        return total;
    }

    size_t contextCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return contexts_.size();
    }

private:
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

    // Advances reader past one command's arguments; sets `keep = false` for
    // transient per-frame commands that should not accumulate in the snapshot.
    static bool skipCommandPayload(CmdReader& r, GlesOp op, bool& keep) {
        keep = true;
        uint32_t n = 0, u = 0;
        uint8_t b = 0;
        const uint8_t* p = nullptr;
        std::string s;

        switch (op) {
            case OP_NOP: return true;
            case OP_CREATE_CONTEXT: return r.skip(8);
            case OP_DESTROY_CONTEXT: return r.skip(4);
            case OP_MAKE_CURRENT: return r.skip(12);
            case OP_SURFACE_RESIZE: return r.skip(8);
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
            case OP_PIXEL_STORE_I:
            case OP_VERTEX_ATTRIB_DIVISOR:
            case OP_BLEND_FUNC:
            case OP_BLEND_EQUATION_SEPARATE:
            case OP_DEPTH_RANGEF:
            case OP_POLYGON_OFFSET:
            case OP_STENCIL_MASK_SEPARATE: return r.skip(8);

            case OP_BIND_BUFFER_BASE:
            case OP_TEX_PARAMETER_I:
            case OP_TEX_PARAMETER_F:
            case OP_SAMPLER_PARAMETER_I:
            case OP_SAMPLER_PARAMETER_F:
            case OP_STENCIL_FUNC:
            case OP_STENCIL_OP: return r.skip(12);

            case OP_BIND_BUFFER_RANGE:
            case OP_COPY_BUFFER_SUB_DATA:
            case OP_TEX_STORAGE_2D:
            case OP_FRAMEBUFFER_TEXTURE_2D:
            case OP_RENDERBUFFER_STORAGE_MULTISAMPLE:
            case OP_VERTEX_ATTRIB_4F:
            case OP_VERTEX_ATTRIB_IPOINTER: return r.skip(20);

            case OP_BUFFER_DATA: {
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
                keep = false;
                return r.skip(4);
            case OP_GENERATE_MIPMAP:
            case OP_BIND_VERTEX_ARRAY:
            case OP_ENABLE_VERTEX_ATTRIB_ARRAY:
            case OP_DISABLE_VERTEX_ATTRIB_ARRAY: return r.skip(4);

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

    struct BindShadow {
        std::unordered_map<uint32_t, uint32_t> buf;
        std::unordered_map<uint32_t, uint32_t> tex;
        std::unordered_map<uint32_t, uint32_t> fbo;
        uint32_t rbo = 0;
        uint32_t vao = 0;
    };

    static void emitNeededBind(GlesOp op, const uint8_t* args, size_t arg_len,
                               const BindShadow& b, std::vector<uint8_t>& out) {
        CmdWriter cw(out);
        if (op == OP_BUFFER_DATA && arg_len >= 4) {
            uint32_t tgt = 0;
            std::memcpy(&tgt, args, 4);
            auto it = b.buf.find(tgt);
            if (it != b.buf.end()) { cw.op(OP_BIND_BUFFER); cw.u32(tgt); cw.u32(it->second); }
        } else if ((op == OP_TEX_IMAGE_2D || op == OP_TEX_SUB_IMAGE_2D ||
                    op == OP_TEX_STORAGE_2D || op == OP_COMPRESSED_TEX_IMAGE_2D ||
                    op == OP_COMPRESSED_TEX_SUB_IMAGE_2D || op == OP_TEX_PARAMETER_I ||
                    op == OP_TEX_PARAMETER_F || op == OP_GENERATE_MIPMAP) && arg_len >= 4) {
            uint32_t tgt = 0;
            std::memcpy(&tgt, args, 4);
            uint32_t bind_tgt = (tgt >= 0x8515 && tgt <= 0x851A) ? 0x8513u : tgt;  // cubemap face -> cubemap
            auto it = b.tex.find(bind_tgt);
            if (it != b.tex.end()) { cw.op(OP_BIND_TEXTURE); cw.u32(bind_tgt); cw.u32(it->second); }
        } else if ((op == OP_FRAMEBUFFER_TEXTURE_2D || op == OP_FRAMEBUFFER_RENDERBUFFER) && arg_len >= 4) {
            uint32_t tgt = 0;
            std::memcpy(&tgt, args, 4);
            auto it = b.fbo.find(tgt);
            if (it == b.fbo.end()) it = b.fbo.find(0x8D40u);
            if (it != b.fbo.end()) { cw.op(OP_BIND_FRAMEBUFFER); cw.u32(tgt); cw.u32(it->second); }
        } else if (op == OP_DRAW_BUFFERS) {
            auto it = b.fbo.find(0x8CA9u);
            if (it == b.fbo.end()) it = b.fbo.find(0x8D40u);
            if (it != b.fbo.end()) { cw.op(OP_BIND_FRAMEBUFFER); cw.u32(0x8CA9u); cw.u32(it->second); }
        } else if (op == OP_RENDERBUFFER_STORAGE || op == OP_RENDERBUFFER_STORAGE_MULTISAMPLE) {
            if (b.rbo) { cw.op(OP_BIND_RENDERBUFFER); cw.u32(0x8D41u); cw.u32(b.rbo); }
        } else if (op == OP_VERTEX_ATTRIB_POINTER || op == OP_VERTEX_ATTRIB_IPOINTER ||
                   op == OP_ENABLE_VERTEX_ATTRIB_ARRAY || op == OP_DISABLE_VERTEX_ATTRIB_ARRAY) {
            cw.op(OP_BIND_VERTEX_ARRAY); cw.u32(b.vao);
            auto it = b.buf.find(0x8892u);
            if (it != b.buf.end()) { cw.op(OP_BIND_BUFFER); cw.u32(0x8892u); cw.u32(it->second); }
        }
    }

    mutable std::mutex mu_;
    std::map<uint32_t, std::vector<uint8_t>> contexts_;
    std::map<uint32_t, BindShadow> ctx_binds_;
    std::map<uint32_t, std::unordered_set<uint64_t>> ctx_blobs_;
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
        {
            std::lock_guard<std::mutex> lk(dc_mu_);
            send_fn_ = std::move(send_fn);
            buffered_fn_ = std::move(buffered_fn);
            browser_connected_.store(true, std::memory_order_release);
        }
        // Defer bootstrap to GlesRelay::RunLoop() so we NEVER block libdatachannel's IO thread!
        bootstrap_pending_.store(true, std::memory_order_release);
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
