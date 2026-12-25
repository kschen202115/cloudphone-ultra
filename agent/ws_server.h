// ws_server.h
// -----------------------------------------------------------------------------
// Zero-dependency RFC 6455 binary WebSocket helper for cloudphone_agent.
// Provides full TCP line-rate throughput (TCP_NODELAY) for WebGPU/WebGL2 UI
// layers, Remote GLES command streams, and ultra-low-latency touch input,
// completely bypassing WebRTC TURN/SCTP throttling (~32 KB/s).
// -----------------------------------------------------------------------------
#pragma once

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cpws {

// Binary WebSocket message channel tags (1-byte prefix):
constexpr uint8_t kChLayerFrame = 1;  // Server -> Browser: raw SceneFrame
constexpr uint8_t kChGlesBatch = 2;   // Server -> Browser: [flags:1B][payload...]
constexpr uint8_t kChTouch = 3;       // Browser -> Server: 6B TouchPacket
constexpr uint8_t kChGlesCaps = 4;    // Browser -> Server: 64B GlesBrowserCaps
constexpr uint8_t kChGlesAck = 5;     // Browser -> Server: 8B GlesFrameAck
constexpr uint8_t kChResync = 6;      // Browser -> Server: request layer keyframe + GLES bootstrap

namespace detail {

// Minimal self-contained SHA-1 (RFC 3174) for WebSocket Sec-WebSocket-Accept
inline void sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    auto rol = [](uint32_t v, int bits) -> uint32_t { return (v << bits) | (v >> (32 - bits)); };
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ull;
    std::vector<uint8_t> msg(data, data + len);
    msg.push_back(0x80u);
    while ((msg.size() % 64) != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));

    for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = msg.data() + chunk + i * 4;
            w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            uint32_t tmp = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    const uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFu);
    }
}

inline std::string base64Encode(const uint8_t* data, size_t len) {
    static const char* kTbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3Fu] : '=');
    }
    return out;
}

inline std::string computeAcceptKey(const std::string& client_key) {
    const std::string combined = client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(combined.data()), combined.size(), digest);
    return base64Encode(digest, 20);
}

inline bool writeAll(int fd, const uint8_t* p, size_t n) {
    size_t sent = 0;
    while (sent < n) {
#ifndef MSG_NOSIGNAL
        ssize_t r = ::send(fd, p + sent, n - sent, 0);
#else
        ssize_t r = ::send(fd, p + sent, n - sent, MSG_NOSIGNAL);
#endif
        if (r > 0) { sent += static_cast<size_t>(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

inline bool readExact(int fd, uint8_t* dst, size_t n, int timeout_ms = 5000) {
    size_t got = 0;
    while (got < n) {
        pollfd pfd{fd, POLLIN, 0};
        int rc = ::poll(&pfd, 1, timeout_ms);
        if (rc <= 0) return false;
        ssize_t r = ::recv(fd, dst + got, n - got, 0);
        if (r > 0) { got += static_cast<size_t>(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

}  // namespace detail

// Single active high-speed WebSocket graphics session (replaces previous client on reconnect)
class GraphicsWsHub {
public:
    using OnMessageFn = std::function<void(uint8_t ch, const uint8_t* data, size_t len)>;
    using OnStateFn = std::function<void(bool connected)>;

    void SetCallbacks(OnMessageFn on_msg, OnStateFn on_state) {
        std::lock_guard<std::mutex> lk(cb_mu_);
        on_msg_ = std::move(on_msg);
        on_state_ = std::move(on_state);
    }

    bool IsConnected() const { return client_fd_.load(std::memory_order_acquire) >= 0; }

    // Send one binary WebSocket message prefixed with 1-byte channel tag.
    bool SendBinary(uint8_t ch, const uint8_t* payload, size_t len) {
        std::lock_guard<std::mutex> lk(tx_mu_);
        int fd = client_fd_.load(std::memory_order_acquire);
        if (fd < 0) return false;

        const size_t total = 1 + len;
        uint8_t hdr[10];
        size_t hlen = 0;
        hdr[0] = 0x82;  // FIN + binary frame
        if (total < 126) {
            hdr[1] = static_cast<uint8_t>(total);
            hlen = 2;
        } else if (total <= 65535) {
            hdr[1] = 126;
            hdr[2] = static_cast<uint8_t>((total >> 8) & 0xFFu);
            hdr[3] = static_cast<uint8_t>(total & 0xFFu);
            hlen = 4;
        } else {
            hdr[1] = 127;
            uint64_t u = static_cast<uint64_t>(total);
            for (int i = 0; i < 8; ++i) hdr[2 + i] = static_cast<uint8_t>((u >> ((7 - i) * 8)) & 0xFFu);
            hlen = 10;
        }

        if (!detail::writeAll(fd, hdr, hlen) || !detail::writeAll(fd, &ch, 1) ||
            (len > 0 && !detail::writeAll(fd, payload, len))) {
            CloseClientFd(fd);
            return false;
        }
        return true;
    }

    // Takes ownership of an already-accepted HTTP socket after Upgrade: websocket
    void HandleUpgradedSocket(int fd, const std::string& sec_ws_key) {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int sndbuf = 4 * 1024 * 1024;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

        const std::string accept = detail::computeAcceptKey(sec_ws_key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        if (!detail::writeAll(fd, reinterpret_cast<const uint8_t*>(resp.data()), resp.size())) {
            ::close(fd);
            return;
        }

        // Replace any previous WebSocket client cleanly
        {
            std::lock_guard<std::mutex> lk(tx_mu_);
            int prev = client_fd_.exchange(fd, std::memory_order_acq_rel);
            if (prev >= 0) {
                ::shutdown(prev, SHUT_RDWR);
                ::close(prev);
            }
        }
        NotifyState(true);

        // Read frames until disconnect
        std::vector<uint8_t> payload;
        while (client_fd_.load(std::memory_order_acquire) == fd) {
            pollfd pfd{fd, POLLIN, 0};
            int rc = ::poll(&pfd, 1, 200);
            if (rc == 0) continue;
            if (rc < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;

            uint8_t h2[2];
            if (!detail::readExact(fd, h2, 2, 2000)) break;
            const uint8_t opcode = h2[0] & 0x0Fu;
            const bool masked = (h2[1] & 0x80u) != 0;
            uint64_t plen = h2[1] & 0x7Fu;
            if (plen == 126) {
                uint8_t ext[2];
                if (!detail::readExact(fd, ext, 2, 2000)) break;
                plen = (uint64_t(ext[0]) << 8) | ext[1];
            } else if (plen == 127) {
                uint8_t ext[8];
                if (!detail::readExact(fd, ext, 8, 2000)) break;
                plen = 0;
                for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
            }
            if (plen > 4 * 1024 * 1024) break;
            uint8_t mask[4] = {0, 0, 0, 0};
            if (masked && !detail::readExact(fd, mask, 4, 2000)) break;
            payload.resize(static_cast<size_t>(plen));
            if (plen > 0 && !detail::readExact(fd, payload.data(), static_cast<size_t>(plen), 2000)) break;
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= mask[i & 3];
            }

            if (opcode == 0x8) break;  // Close
            if (opcode == 0x9) {       // Ping -> Pong
                std::lock_guard<std::mutex> lk(tx_mu_);
                uint8_t pong[2] = {0x8A, 0x00};
                detail::writeAll(fd, pong, 2);
                continue;
            }
            if (opcode == 0x2 && !payload.empty()) {
                OnMessageFn fn;
                { std::lock_guard<std::mutex> lk(cb_mu_); fn = on_msg_; }
                if (fn) fn(payload[0], payload.data() + 1, payload.size() - 1);
            }
        }

        if (CloseClientFd(fd)) {
            NotifyState(false);
        }
    }

    void CloseAll() {
        std::lock_guard<std::mutex> lk(tx_mu_);
        int prev = client_fd_.exchange(-1, std::memory_order_acq_rel);
        if (prev >= 0) {
            ::shutdown(prev, SHUT_RDWR);
            ::close(prev);
        }
    }

private:
    bool CloseClientFd(int fd) {
        int expected = fd;
        if (client_fd_.compare_exchange_strong(expected, -1, std::memory_order_acq_rel)) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
            return true;
        }
        return false;
    }

    void NotifyState(bool connected) {
        OnStateFn fn;
        { std::lock_guard<std::mutex> lk(cb_mu_); fn = on_state_; }
        if (fn) fn(connected);
    }

    std::atomic<int> client_fd_{-1};
    std::mutex tx_mu_;
    std::mutex cb_mu_;
    OnMessageFn on_msg_;
    OnStateFn on_state_;
};

}  // namespace cpws
