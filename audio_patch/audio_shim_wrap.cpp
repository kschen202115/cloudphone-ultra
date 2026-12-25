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
#include <mutex>
#include <vector>
#include "audio_tap_protocol.h"

namespace {
constexpr const char* kLogTag = "CloudPhoneAudioWrap";
extern "C" int __android_log_print(int prio, const char* tag, const char* fmt, ...);
#define WRAP_LOGI(...) __android_log_print(4, kLogTag, __VA_ARGS__)
#define WRAP_LOGW(...) __android_log_print(5, kLogTag, __VA_ARGS__)
struct TapSender {
    std::mutex mu;
    int fd = -1;
    sockaddr_un addr{};
    socklen_t addr_len = 0;
    std::atomic<uint64_t> seq{0};
    std::vector<uint8_t> buf;
    ~TapSender() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }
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
        std::lock_guard<std::mutex> lk(mu);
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
    audio_format_t format = AUDIO_FORMAT_PCM_16_BIT;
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

static int common_set_sample_rate(struct audio_stream* stream, uint32_t rate) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper.common));
    int rc = (w->real && w->real->common.set_sample_rate) ? w->real->common.set_sample_rate(&w->real->common, rate) : 0;
    if (rc == 0 && rate > 0) w->rate = rate;
    return rc;
}

static int common_set_format(struct audio_stream* stream, audio_format_t format) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper.common));
    int rc = (w->real && w->real->common.set_format) ? w->real->common.set_format(&w->real->common, format) : 0;
    if (rc == 0) w->format = format;
    return rc;
}

static audio_devices_t common_get_device(const struct audio_stream* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream*>(stream)) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.get_device) return w->real->common.get_device(&w->real->common);
    return AUDIO_DEVICE_OUT_SPEAKER;
}

static int common_set_device(struct audio_stream* stream, audio_devices_t device) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper.common));
    if (w->real && w->real->common.set_device) return w->real->common.set_device(&w->real->common, device);
    return 0;
}

static uint32_t wrapped_get_latency(const struct audio_stream_out* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream_out*>(stream)) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->get_latency) return w->real->get_latency(w->real);
    return 20;
}

static int wrapped_set_volume(struct audio_stream_out* stream, float left, float right) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->set_volume) return w->real->set_volume(w->real, left, right);
    return -ENOSYS;
}

static int wrapped_get_render_position(const struct audio_stream_out* stream, uint32_t* dsp_frames) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream_out*>(stream)) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->get_render_position) return w->real->get_render_position(w->real, dsp_frames);
    return -EINVAL;
}

static int wrapped_get_next_write_timestamp(const struct audio_stream_out* stream, int64_t* timestamp) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream_out*>(stream)) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->get_next_write_timestamp) return w->real->get_next_write_timestamp(w->real, timestamp);
    return -EINVAL;
}

static int wrapped_pause(struct audio_stream_out* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->pause) return w->real->pause(w->real);
    return -ENOSYS;
}

static int wrapped_resume(struct audio_stream_out* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->resume) return w->real->resume(w->real);
    return -ENOSYS;
}

static int wrapped_drain(struct audio_stream_out* stream, audio_drain_type_t type) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->drain) return w->real->drain(w->real, type);
    return -ENOSYS;
}

static int wrapped_flush(struct audio_stream_out* stream) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->flush) return w->real->flush(w->real);
    return -ENOSYS;
}

static int wrapped_get_presentation_position(const struct audio_stream_out* stream, uint64_t* frames, struct timespec* timestamp) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(const_cast<audio_stream_out*>(stream)) - offsetof(WrappedOut, wrapper));
    if (w->real && w->real->get_presentation_position) return w->real->get_presentation_position(w->real, frames, timestamp);
    return -EINVAL;
}

static ssize_t wrapped_write(audio_stream_out* stream, const void* buffer, size_t bytes) {
    auto* w = reinterpret_cast<WrappedOut*>(reinterpret_cast<uint8_t*>(stream) - offsetof(WrappedOut, wrapper));
    if (w->tap && buffer && bytes > 0 && w->format == AUDIO_FORMAT_PCM_16_BIT) {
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
    audio_channel_mask_t ch_mask = (config && config->channel_mask != 0) ? config->channel_mask : AUDIO_CHANNEL_OUT_STEREO;
    if (real_out->common.get_channels) {
        audio_channel_mask_t rm = real_out->common.get_channels(&real_out->common);
        if (rm != 0) ch_mask = rm;
    }
    uint32_t ch_cnt = audio_channel_count_from_out_mask(ch_mask);
    wo->ch = static_cast<uint16_t>(ch_cnt > 0 ? ch_cnt : 2);
    if (config && config->format != AUDIO_FORMAT_DEFAULT) wo->format = config->format;
    if (real_out->common.get_format) {
        wo->format = real_out->common.get_format(&real_out->common);
    }
    // Zero-init wrapper and only populate wrapped thunks so stock HAL methods
    // are never invoked with &wo->wrapper as their `this` pointer.
    memset(&wo->wrapper, 0, sizeof(wo->wrapper));
    wo->wrapper.common.get_sample_rate = common_get_sample_rate;
    if (real_out->common.set_sample_rate) wo->wrapper.common.set_sample_rate = common_set_sample_rate;
    wo->wrapper.common.get_buffer_size = common_get_buffer_size;
    wo->wrapper.common.get_channels = common_get_channels;
    wo->wrapper.common.get_format = common_get_format;
    if (real_out->common.set_format) wo->wrapper.common.set_format = common_set_format;
    wo->wrapper.common.standby = common_standby;
    wo->wrapper.common.dump = common_dump;
    if (real_out->common.get_device) wo->wrapper.common.get_device = common_get_device;
    if (real_out->common.set_device) wo->wrapper.common.set_device = common_set_device;
    wo->wrapper.common.get_parameters = common_get_parameters;
    wo->wrapper.common.set_parameters = common_set_parameters;
    wo->wrapper.common.add_audio_effect = common_add_audio_effect;
    wo->wrapper.common.remove_audio_effect = common_remove_audio_effect;
    wo->wrapper.get_latency = wrapped_get_latency;
    if (real_out->set_volume) wo->wrapper.set_volume = wrapped_set_volume;
    wo->wrapper.write = wrapped_write;
    wo->wrapper.get_render_position = wrapped_get_render_position;
    if (real_out->get_next_write_timestamp) wo->wrapper.get_next_write_timestamp = wrapped_get_next_write_timestamp;
    if (real_out->pause) wo->wrapper.pause = wrapped_pause;
    if (real_out->resume) wo->wrapper.resume = wrapped_resume;
    if (real_out->drain) wo->wrapper.drain = wrapped_drain;
    if (real_out->flush) wo->wrapper.flush = wrapped_flush;
    if (real_out->get_presentation_position) wo->wrapper.get_presentation_position = wrapped_get_presentation_position;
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

static uint32_t dev_get_supported_devices(const struct audio_hw_device* dev) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(const_cast<audio_hw_device*>(dev)) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->get_supported_devices) ? wd->real->get_supported_devices(wd->real) : 0;
}
static int dev_init_check(const struct audio_hw_device* dev) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(const_cast<audio_hw_device*>(dev)) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->init_check) ? wd->real->init_check(wd->real) : 0;
}
static int dev_set_voice_volume(struct audio_hw_device* dev, float volume) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->set_voice_volume) ? wd->real->set_voice_volume(wd->real, volume) : 0;
}
static int dev_set_master_volume(struct audio_hw_device* dev, float volume) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->set_master_volume) ? wd->real->set_master_volume(wd->real, volume) : -ENOSYS;
}
static int dev_get_master_volume(struct audio_hw_device* dev, float* volume) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->get_master_volume) ? wd->real->get_master_volume(wd->real, volume) : -ENOSYS;
}
static int dev_set_mode(struct audio_hw_device* dev, audio_mode_t mode) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->set_mode) ? wd->real->set_mode(wd->real, mode) : 0;
}
static int dev_set_mic_mute(struct audio_hw_device* dev, bool state) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->set_mic_mute) ? wd->real->set_mic_mute(wd->real, state) : -ENOSYS;
}
static int dev_get_mic_mute(const struct audio_hw_device* dev, bool* state) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(const_cast<audio_hw_device*>(dev)) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->get_mic_mute) ? wd->real->get_mic_mute(wd->real, state) : -ENOSYS;
}
static int dev_set_parameters(struct audio_hw_device* dev, const char* kv_pairs) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->set_parameters) ? wd->real->set_parameters(wd->real, kv_pairs) : 0;
}
static char* dev_get_parameters(const struct audio_hw_device* dev, const char* keys) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(const_cast<audio_hw_device*>(dev)) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->get_parameters) ? wd->real->get_parameters(wd->real, keys) : strdup("");
}
static size_t dev_get_input_buffer_size(const struct audio_hw_device* dev, const struct audio_config* config) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(const_cast<audio_hw_device*>(dev)) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->get_input_buffer_size) ? wd->real->get_input_buffer_size(wd->real, config) : 0;
}
static int dev_open_input_stream(struct audio_hw_device* dev, audio_io_handle_t handle,
                                 audio_devices_t devices, struct audio_config* config,
                                 struct audio_stream_in** stream_in, audio_input_flags_t flags,
                                 const char* address, audio_source_t source) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->open_input_stream)
        ? wd->real->open_input_stream(wd->real, handle, devices, config, stream_in, flags, address, source)
        : -ENOSYS;
}
static void dev_close_input_stream(struct audio_hw_device* dev, struct audio_stream_in* stream_in) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    if (wd->real && wd->real->close_input_stream) wd->real->close_input_stream(wd->real, stream_in);
}
static int dev_dump(const struct audio_hw_device* dev, int fd) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(const_cast<audio_hw_device*>(dev)) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->dump) ? wd->real->dump(wd->real, fd) : 0;
}
static int dev_set_master_mute(struct audio_hw_device* dev, bool mute) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->set_master_mute) ? wd->real->set_master_mute(wd->real, mute) : -ENOSYS;
}
static int dev_get_master_mute(struct audio_hw_device* dev, bool* mute) {
    auto* wd = reinterpret_cast<WrappedDev*>(reinterpret_cast<uint8_t*>(dev) - offsetof(WrappedDev, wrapper));
    return (wd->real && wd->real->get_master_mute) ? wd->real->get_master_mute(wd->real, mute) : -ENOSYS;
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
    memset(&wd->wrapper, 0, sizeof(wd->wrapper));
    wd->wrapper.common.tag = wd->real->common.tag;
    wd->wrapper.common.version = wd->real->common.version;
    wd->wrapper.common.module = const_cast<hw_module_t*>(module);
    wd->wrapper.common.close = wrapped_close;
    if (wd->real->get_supported_devices) wd->wrapper.get_supported_devices = dev_get_supported_devices;
    if (wd->real->init_check) wd->wrapper.init_check = dev_init_check;
    if (wd->real->set_voice_volume) wd->wrapper.set_voice_volume = dev_set_voice_volume;
    if (wd->real->set_master_volume) wd->wrapper.set_master_volume = dev_set_master_volume;
    if (wd->real->get_master_volume) wd->wrapper.get_master_volume = dev_get_master_volume;
    if (wd->real->set_mode) wd->wrapper.set_mode = dev_set_mode;
    if (wd->real->set_mic_mute) wd->wrapper.set_mic_mute = dev_set_mic_mute;
    if (wd->real->get_mic_mute) wd->wrapper.get_mic_mute = dev_get_mic_mute;
    if (wd->real->set_parameters) wd->wrapper.set_parameters = dev_set_parameters;
    if (wd->real->get_parameters) wd->wrapper.get_parameters = dev_get_parameters;
    if (wd->real->get_input_buffer_size) wd->wrapper.get_input_buffer_size = dev_get_input_buffer_size;
    wd->wrapper.open_output_stream = wrapped_open_output_stream;
    wd->wrapper.close_output_stream = wrapped_close_output_stream;
    if (wd->real->open_input_stream) wd->wrapper.open_input_stream = dev_open_input_stream;
    if (wd->real->close_input_stream) wd->wrapper.close_input_stream = dev_close_input_stream;
    if (wd->real->dump) wd->wrapper.dump = dev_dump;
    if (wd->real->set_master_mute) wd->wrapper.set_master_mute = dev_set_master_mute;
    if (wd->real->get_master_mute) wd->wrapper.get_master_mute = dev_get_master_mute;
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
