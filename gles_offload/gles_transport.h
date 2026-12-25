// gles_transport.h
// -----------------------------------------------------------------------------
// Unix domain socket transport between Android EGL/GLESv2 shim and
// cloudphone_agent (/data/local/tmp/gles_offload.sock).
// -----------------------------------------------------------------------------
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "gles_protocol.h"

namespace gles {

class GlesTransport {
public:
    GlesTransport() = default;
    ~GlesTransport() { closeSock(); }

    bool connectIfNeeded(const std::string& proc_name) {
        std::lock_guard<std::mutex> lk(mu_);
        if (fd_ >= 0) return true;

        int s = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) return false;
        ::fcntl(s, F_SETFD, FD_CLOEXEC);

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const char* p = ::getenv("CLOUDPHONE_GLES_SOCK");
        if (!p || !*p) p = kDefaultGlesSockPath;
        std::strncpy(addr.sun_path, p, sizeof(addr.sun_path) - 1);

        if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(s);
            return false;
        }
        // Reasonable send/recv buffers for large texture uploads
        int buf_sz = 2 * 1024 * 1024;
        ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

        fd_ = s;
        proc_name_ = proc_name;

        // Send MSG_PROC_HELLO
        std::vector<uint8_t> hello;
        CmdWriter w(hello);
        w.u32(static_cast<uint32_t>(::getpid()));
        w.str(proc_name);
        sendPacketLocked(MSG_PROC_HELLO, 0, 0, 0, hello.data(), hello.size());

        // Non-blocking poll briefly (up to 50ms) for initial MSG_HELLO_CAPS from agent
        drainIncomingLocked(50);
        return true;
    }

    bool isConnected() const {
        return fd_.load(std::memory_order_acquire) >= 0;
    }

    GlesBrowserCaps caps() const {
        std::lock_guard<std::mutex> lk(mu_);
        return caps_;
    }

    // Send a batch of GLES commands for a context. Compresses with LZ4 when beneficial.
    bool sendCommandBatch(uint32_t context_id, uint32_t frame_seq, bool has_swap,
                          const std::vector<uint8_t>& raw_cmds) {
        if (raw_cmds.empty()) return true;
        std::lock_guard<std::mutex> lk(mu_);
        if (fd_ < 0) return false;

        uint16_t flags = has_swap ? kMsgFlagHasSwap : 0;
        const uint8_t* tx_ptr = raw_cmds.data();
        size_t tx_len = raw_cmds.size();

        if (raw_cmds.size() >= 512) {
            const int bound = lz4Bound(static_cast<int>(raw_cmds.size()));
            if (static_cast<int>(lz4_buf_.size()) < bound) lz4_buf_.resize(static_cast<size_t>(bound));
            int csz = lz4Compress(raw_cmds.data(), static_cast<int>(raw_cmds.size()),
                                  lz4_buf_.data(), static_cast<int>(lz4_buf_.size()));
            if (csz > 0 && static_cast<size_t>(csz) + 32 < raw_cmds.size()) {
                flags |= kMsgFlagLz4;
                tx_ptr = lz4_buf_.data();
                tx_len = static_cast<size_t>(csz);
            }
        }

        bool ok = sendPacketLocked(MSG_CMD_BATCH, flags, context_id, frame_seq,
                                   tx_ptr, tx_len, static_cast<uint32_t>(raw_cmds.size()));
        if (!ok) {
            closeSockLocked();
            return false;
        }

        // Drain any pending ACKs / caps updates
        drainIncomingLocked(0);

        // Gentle pacing on swap: keep at most 2 frames in flight when browser is ACKing
        if (has_swap && last_acked_seq_ > 0 && frame_seq > last_acked_seq_ + 2) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(40);
            while (frame_seq > last_acked_seq_ + 2 && fd_ >= 0) {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                int rem_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (rem_ms <= 0) break;
                drainIncomingLocked(rem_ms);
            }
        }
        return true;
    }

    void sendDiagnostic(uint32_t context_id, const std::string& msg) {
        std::lock_guard<std::mutex> lk(mu_);
        if (fd_ < 0) return;
        sendPacketLocked(MSG_DIAGNOSTIC, 0, context_id, 0,
                         reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
    }

    // Track whether a blob hash was already uploaded on this connection.
    bool markBlobSent(uint64_t h) {
        std::lock_guard<std::mutex> lk(mu_);
        if (sent_blobs_.size() > 8192) sent_blobs_.clear();
        return sent_blobs_.insert(h).second;
    }

    void closeSock() {
        std::lock_guard<std::mutex> lk(mu_);
        closeSockLocked();
    }

private:
    void closeSockLocked() {
        int s = fd_.exchange(-1, std::memory_order_acq_rel);
        if (s >= 0) ::close(s);
        sent_blobs_.clear();
    }

    bool writeAllLocked(const void* data, size_t len) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        size_t sent = 0;
        while (sent < len) {
#ifndef MSG_NOSIGNAL
            ssize_t n = ::send(fd_, p + sent, len - sent, 0);
#else
            ssize_t n = ::send(fd_, p + sent, len - sent, MSG_NOSIGNAL);
#endif
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        return true;
    }

    bool readExactLocked(void* dst, size_t len, int timeout_ms) {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < len) {
            if (timeout_ms >= 0) {
                pollfd pfd{fd_, POLLIN, 0};
                int rc = ::poll(&pfd, 1, timeout_ms);
                if (rc <= 0) return false;
            }
            ssize_t n = ::recv(fd_, p + got, len - got, 0);
            if (n > 0) {
                got += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        return true;
    }

    bool sendPacketLocked(uint16_t type, uint16_t flags, uint32_t ctx_id, uint32_t frame_seq,
                          const uint8_t* payload, size_t payload_len, uint32_t raw_bytes = 0) {
        GlesMsgHeader hdr{};
        hdr.magic = kGlesMagic;
        hdr.version = kGlesVersion;
        hdr.msg_type = type;
        hdr.flags = flags;
        hdr.context_id = ctx_id;
        hdr.frame_seq = frame_seq;
        hdr.raw_bytes = raw_bytes ? raw_bytes : static_cast<uint32_t>(payload_len);
        hdr.payload_bytes = static_cast<uint32_t>(payload_len);
        if (!writeAllLocked(&hdr, sizeof(hdr))) return false;
        if (payload && payload_len > 0) {
            if (!writeAllLocked(payload, payload_len)) return false;
        }
        return true;
    }

    void drainIncomingLocked(int initial_timeout_ms) {
        if (fd_ < 0) return;
        int wait_ms = initial_timeout_ms;
        for (int iter = 0; iter < 16; ++iter) {
            pollfd pfd{fd_, POLLIN, 0};
            int rc = ::poll(&pfd, 1, wait_ms);
            wait_ms = 0;
            if (rc <= 0) break;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                closeSockLocked();
                break;
            }
            GlesMsgHeader hdr{};
            if (!readExactLocked(&hdr, sizeof(hdr), 50)) {
                closeSockLocked();
                break;
            }
            if (hdr.magic != kGlesMagic || hdr.payload_bytes > 4 * 1024 * 1024) {
                closeSockLocked();
                break;
            }
            std::vector<uint8_t> body(hdr.payload_bytes);
            if (hdr.payload_bytes > 0 && !readExactLocked(body.data(), body.size(), 100)) {
                closeSockLocked();
                break;
            }
            if (hdr.msg_type == MSG_HELLO_CAPS && body.size() == sizeof(GlesBrowserCaps)) {
                std::memcpy(&caps_, body.data(), sizeof(GlesBrowserCaps));
            } else if (hdr.msg_type == MSG_FRAME_ACK && body.size() == sizeof(GlesFrameAck)) {
                GlesFrameAck ack{};
                std::memcpy(&ack, body.data(), sizeof(ack));
                if (ack.frame_seq > last_acked_seq_) last_acked_seq_ = ack.frame_seq;
            }
        }
    }

    mutable std::mutex mu_;
    std::atomic<int> fd_{-1};
    std::string proc_name_;
    GlesBrowserCaps caps_{};
    uint32_t last_acked_seq_ = 0;
    std::vector<uint8_t> lz4_buf_;
    std::unordered_set<uint64_t> sent_blobs_;
};

}  // namespace gles
