#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <vector>
#include "audio_tap_protocol.h"

namespace {
constexpr const char* kLogTag = "CloudPhoneAudioWrap";
extern "C" int __android_log_print(int prio, const char* tag, const char* fmt, ...);
#define WRAP_LOGI(...) __android_log_print(4, kLogTag, __VA_ARGS__)
#define WRAP_LOGW(...) __android_log_print(5, kLogTag, __VA_ARGS__)
struct TapSender {
    int fd = -1;
    sockaddr_un addr{};
    socklen_t addr_len = 0;
    std::atomic<uint64_t> seq{0};
    std::vector<uint8_t> buf;
    void ensure() {
        if (fd >= 0) return;
        int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (s < 0) return;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        const char* p = getenv("CLOUDPHONE_AUDIO_TAP_SOCK");
        if (!p || !*p) p = audiotap::kDefaultAudioSockPath;
        strncpy(addr.sun_path, p, sizeof(addr.sun_path) - 1);
        addr_len = sizeof(addr);
        fd = s;
    }
    void send_pcm(uint32_t rate, uint16_t ch, const void* pcm, size_t bytes) {
        if (!pcm || bytes == 0) return;
        ensure();
        if (fd < 0) return;
        audiotap::AudioPacketHeader hdr{};
        hdr.magic = audiotap::kAudioTapMagic;
        hdr.version = audiotap::kAudioTapVersion;
        hdr.sample_rate = rate;
        hdr.channels = ch;
        hdr.format = 1;
        hdr.payload_bytes = static_cast<uint32_t>(bytes);
        hdr.seq = seq.fetch_add(1, std::memory_order_relaxed) + 1;
        size_t total = sizeof(hdr) + bytes;
        if (buf.size() < total) buf.resize(total);
        memcpy(buf.data(), &hdr, sizeof(hdr));
        memcpy(buf.data() + sizeof(hdr), pcm, bytes);
        ssize_t sent = sendto(fd, buf.data(), total, MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&addr), addr_len);
        uint64_t nseq = hdr.seq;
        if (sent < 0) {
            if (nseq == 1 || (nseq % 500) == 0) WRAP_LOGW("sendto(%s) failed: %s (seq=%llu)", addr.sun_path, strerror(errno), (unsigned long long)nseq);
        } else if (nseq == 1 || (nseq % 500) == 0) {
            WRAP_LOGI("sendto(%s) ok: %zd bytes rate=%u ch=%u seq=%llu", addr.sun_path, sent, rate, ch, (unsigned long long)nseq);
        }
    }
};

struct WrappedOut {
    audio_stream_out* real = nullptr;
    TapSender* tap = nullptr;
    audio_stream_out wrapper{};
    uint32_t rate = 44100;
    uint16_t ch = 2;
};

struct WrappedDev {
    audio_hw_device* real = nullptr;
    TapSender tap;
    audio_hw_device wrapper{};
};

static void* g_stock_handle = nullptr;
static hw_module_t* g_stock_hmi = nullptr;

static void load_stock() {
    if (g_stock_hmi) return;
    const char* candidates[] = {
#if defined(__LP64__)
        "/vendor/lib64/hw/audio.primary.stock.so",
        "/data/local/tmp/stock_audio/audio.primary.default.so.64",
#else
        "/vendor/lib/hw/audio.primary.stock.so",
        "/data/local/tmp/stock_audio/audio.primary.default.so.32",
#endif
    };
    for (auto* c : candidates) {
        g_stock_handle = dlopen(c, RTLD_NOW | RTLD_LOCAL);
        if (g_stock_handle) {
            g_stock_hmi = reinterpret_cast<hw_module_t*>(dlsym(g_stock_handle, "HMI"));
            if (g_stock_hmi) break;
            dlclose(g_stock_handle);
            g_stock_handle = nullptr;
        }
    }
}

static uint32_t common_get_sample_rate(const struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.get_sample_rate) return w->real->common.get_sample_rate(&w->real->common);
    return w->rate ? w->rate : 44100;
}

static size_t common_get_buffer_size(const struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.get_buffer_size) {
        size_t sz = w->real->common.get_buffer_size(&w->real->common);
        if (sz > 0) return sz;
    }
    return static_cast<size_t>(w->rate ? w->rate : 44100) * (w->ch ? w->ch : 2) * 2 / 50;
}

static audio_channel_mask_t common_get_channels(const struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.get_channels) return w->real->common.get_channels(&w->real->common);
    return AUDIO_CHANNEL_OUT_STEREO;
}

static audio_format_t common_get_format(const struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.get_format) return w->real->common.get_format(&w->real->common);
    return AUDIO_FORMAT_PCM_16_BIT;
}

static size_t common_get_frame_size(const struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    return static_cast<size_t>(w->ch ? w->ch : 2) * sizeof(int16_t);
}

static int common_standby(struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.standby) return w->real->common.standby(&w->real->common);
    return 0;
}

static int common_dump(const struct audio_stream* stream, int fd) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.dump) return w->real->common.dump(&w->real->common, fd);
    return 0;
}

static char* common_get_parameters(const struct audio_stream* stream, const char* keys) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.get_parameters) return w->real->common.get_parameters(&w->real->common, keys);
    return strdup("");
}

static int common_set_parameters(struct audio_stream* stream, const char* kv_pairs) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.set_parameters) return w->real->common.set_parameters(&w->real->common, kv_pairs);
    return 0;
}

static int common_add_audio_effect(const struct audio_stream* stream, effect_handle_t effect) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.add_audio_effect) return w->real->common.add_audio_effect(&w->real->common, effect);
    return 0;
}

static int common_remove_audio_effect(const struct audio_stream* stream, effect_handle_t effect) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.remove_audio_effect) return w->real->common.remove_audio_effect(&w->real->common, effect);
    return 0;
}

static ssize_t wrapped_write(audio_stream_out* stream, const void* buffer, size_t bytes) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->tap && buffer && bytes > 0) {
        w->tap->send_pcm(w->rate, w->ch, buffer, bytes);
    }
    if (w->real && w->real->write) return w->real->write(w->real, buffer, bytes);
    return static_cast<ssize_t>(bytes);
}

static int wrapped_open_output_stream(struct audio_hw_device* dev,
                                      audio_io_handle_t handle,
                                      audio_devices_t devices,
                                      audio_output_flags_t flags,
                                      struct audio_config* config,
                                      struct audio_stream_out** stream_out,
                                      const char* address) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    if (!wd->real || !wd->real->open_output_stream) return -ENODEV;
    audio_stream_out* real_out = nullptr;
    int rc = wd->real->open_output_stream(wd->real, handle, devices, flags, config, &real_out, address);
    if (rc != 0 || !real_out) return rc;
    auto* wo = new WrappedOut();
    wo->real = real_out;
    wo->tap = &wd->tap;
    if (config && config->sample_rate > 0) wo->rate = config->sample_rate;
    if (real_out->common.get_sample_rate) {
        uint32_t r = real_out->common.get_sample_rate(&real_out->common);
        if (r > 0) wo->rate = r;
    }
    wo->wrapper = *real_out;
    wo->wrapper.common.get_sample_rate = common_get_sample_rate;
    wo->wrapper.common.get_buffer_size = common_get_buffer_size;
    wo->wrapper.common.get_channels = common_get_channels;
    wo->wrapper.common.get_format = common_get_format;
    wo->wrapper.common.standby = common_standby;
    wo->wrapper.common.dump = common_dump;
    wo->wrapper.common.get_parameters = common_get_parameters;
    wo->wrapper.common.set_parameters = common_set_parameters;
    wo->wrapper.common.add_audio_effect = common_add_audio_effect;
    wo->wrapper.common.remove_audio_effect = common_remove_audio_effect;
    wo->wrapper.write = wrapped_write;
    *stream_out = &wo->wrapper;
    return 0;
}

static void wrapped_close_output_stream(struct audio_hw_device* dev, struct audio_stream_out* stream_out) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    if (!stream_out) return;
    auto* wo = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream_out) - offsetof(WrappedOut, wrapper));
    if (wd->real && wd->real->close_output_stream && wo->real) {
        wd->real->close_output_stream(wd->real, wo->real);
    }
    delete wo;
}

static int wrapped_close(hw_device_t* dev) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper.common));
    int rc = 0;
    if (wd->real && wd->real->common.close) rc = wd->real->common.close(&wd->real->common);
    delete wd;
    return rc;
}

static int wrapped_open(const hw_module_t* module, const char* name, hw_device_t** device) {
    load_stock();
    if (!g_stock_hmi || !g_stock_hmi->methods || !g_stock_hmi->methods->open) return -ENODEV;
    hw_device_t* real_dev = nullptr;
    int rc = g_stock_hmi->methods->open(g_stock_hmi, name, &real_dev);
    if (rc != 0 || !real_dev) return rc;
    auto* wd = new WrappedDev();
    wd->real = reinterpret_cast<audio_hw_device*>(real_dev);
    wd->wrapper = *wd->real;
    wd->wrapper.common.close = wrapped_close;
    wd->wrapper.open_output_stream = wrapped_open_output_stream;
    wd->wrapper.close_output_stream = wrapped_close_output_stream;
    WRAP_LOGI("wrapped_open ok: name=%s real=%p stock_hmi=%p", name ? name : "", real_dev, g_stock_hmi);
    *device = &wd->wrapper.common;
    return 0;
}

hw_module_methods_t g_methods = { .open = wrapped_open };
} // namespace

extern "C" __attribute__((visibility("default"))) audio_module HMI = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = 0,
        .id = "audio",
        .name = "CloudPhone Stock Audio Tap Wrapper",
        .author = "cloudphone-ultra",
        .methods = &g_methods,
    },
};
