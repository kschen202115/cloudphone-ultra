// audio_primary_redroid.cpp
// Minimal Android 12 (API 31) ARM64 audio HAL export tap.
// Sends non-blocking PCM datagrams to /data/local/tmp/audio_pcm.sock
// without performing resampling or Opus encoding inside audioserver.

#include <errno.h>
#include <fcntl.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <new>
#include <vector>

#include "audio_tap_protocol.h"

#define LOG_TAG "audio_primary_redroid"

namespace {

struct RedroidAudioDevice {
    audio_hw_device device{};
    std::mutex sock_mutex;
    int sock_fd = -1;
    sockaddr_un addr{};
    socklen_t addr_len = 0;
    std::atomic<uint64_t> seq{0};
};

struct RedroidStreamOut {
    audio_stream_out stream{};
    RedroidAudioDevice* dev = nullptr;
    uint32_t sample_rate = 48000;
    audio_channel_mask_t channel_mask = AUDIO_CHANNEL_OUT_STEREO;
    audio_format_t format = AUDIO_FORMAT_PCM_16_BIT;
    bool standby = true;
    uint64_t next_write_ns = 0;
    std::vector<uint8_t> pkt_buf;
};

uint64_t MonotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void EnsureSocket(RedroidAudioDevice* dev) {
    if (dev->sock_fd >= 0) return;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    memset(&dev->addr, 0, sizeof(dev->addr));
    dev->addr.sun_family = AF_UNIX;
    const char* path = getenv("CLOUDPHONE_AUDIO_TAP_SOCK");
    if (!path || !*path) path = audiotap::kDefaultAudioSockPath;
    strncpy(dev->addr.sun_path, path, sizeof(dev->addr.sun_path) - 1);
    dev->addr_len = sizeof(dev->addr);
    dev->sock_fd = fd;
}

uint32_t OutGetSampleRate(const audio_stream* s) {
    auto* out = reinterpret_cast<const RedroidStreamOut*>(s);
    return out->sample_rate;
}

int OutSetSampleRate(audio_stream* s, uint32_t rate) {
    auto* out = reinterpret_cast<RedroidStreamOut*>(s);
    out->sample_rate = rate;
    return 0;
}

size_t OutGetBufferSize(const audio_stream* s) {
    auto* out = reinterpret_cast<const RedroidStreamOut*>(s);
    uint32_t ch = audio_channel_count_from_out_mask(out->channel_mask);
    if (ch == 0) ch = 2;
    return (out->sample_rate / 50) * ch * sizeof(int16_t); // ~20ms
}

audio_channel_mask_t OutGetChannels(const audio_stream* s) {
    return reinterpret_cast<const RedroidStreamOut*>(s)->channel_mask;
}

audio_format_t OutGetFormat(const audio_stream* s) {
    return reinterpret_cast<const RedroidStreamOut*>(s)->format;
}

int OutSetFormat(audio_stream* s, audio_format_t format) {
    reinterpret_cast<RedroidStreamOut*>(s)->format = format;
    return 0;
}

int OutStandby(audio_stream* s) {
    auto* out = reinterpret_cast<RedroidStreamOut*>(s);
    out->standby = true;
    out->next_write_ns = 0;
    return 0;
}

int OutDump(const audio_stream* s, int fd) {
    (void)s;
    (void)fd;
    return 0;
}

audio_devices_t OutGetDevice(const audio_stream* s) {
    (void)s;
    return AUDIO_DEVICE_OUT_SPEAKER;
}

int OutSetDevice(audio_stream* s, audio_devices_t device) {
    (void)s;
    (void)device;
    return 0;
}

int OutSetParameters(audio_stream* s, const char* kv_pairs) {
    (void)s;
    (void)kv_pairs;
    return 0;
}

char* OutGetParameters(const audio_stream* s, const char* keys) {
    (void)s;
    (void)keys;
    return strdup("");
}

int OutAddAudioEffect(const audio_stream* s, effect_handle_t effect) {
    (void)s;
    (void)effect;
    return 0;
}

int OutRemoveAudioEffect(const audio_stream* s, effect_handle_t effect) {
    (void)s;
    (void)effect;
    return 0;
}

uint32_t OutGetLatency(const audio_stream_out* s) {
    (void)s;
    return 20;
}

int OutSetVolume(audio_stream_out* s, float left, float right) {
    (void)s;
    (void)left;
    (void)right;
    return 0;
}

ssize_t OutWrite(audio_stream_out* s, const void* buffer, size_t bytes) {
    auto* out = reinterpret_cast<RedroidStreamOut*>(s);
    out->standby = false;
    uint32_t ch = audio_channel_count_from_out_mask(out->channel_mask);
    if (ch == 0) ch = 2;
    if (out->dev && buffer && bytes > 0 && out->format == AUDIO_FORMAT_PCM_16_BIT) {
        audiotap::AudioPacketHeader hdr{};
        hdr.magic = audiotap::kAudioTapMagic;
        hdr.version = audiotap::kAudioTapVersion;
        hdr.sample_rate = out->sample_rate;
        hdr.channels = static_cast<uint16_t>(ch);
        hdr.format = 1;
        hdr.payload_bytes = static_cast<uint32_t>(bytes);
        hdr.seq = out->dev->seq.fetch_add(1, std::memory_order_relaxed) + 1;

        const size_t total = sizeof(hdr) + bytes;
        if (out->pkt_buf.size() < total) out->pkt_buf.resize(total);
        memcpy(out->pkt_buf.data(), &hdr, sizeof(hdr));
        memcpy(out->pkt_buf.data() + sizeof(hdr), buffer, bytes);

        std::lock_guard<std::mutex> lk(out->dev->sock_mutex);
        EnsureSocket(out->dev);
        if (out->dev->sock_fd >= 0) {
            sendto(out->dev->sock_fd, out->pkt_buf.data(), total, MSG_DONTWAIT,
                   reinterpret_cast<const sockaddr*>(&out->dev->addr), out->dev->addr_len);
        }
    }
    // Pace writes to real-time playback duration so AudioFlinger does not
    // drain buffers at CPU speed.
    const size_t frame_bytes = static_cast<size_t>(ch) * sizeof(int16_t);
    if (out->sample_rate > 0 && frame_bytes > 0 && bytes > 0) {
        const uint64_t frames = bytes / frame_bytes;
        const uint64_t dur_ns = (frames * 1000000000ull) / out->sample_rate;
        const uint64_t now = MonotonicNs();
        if (out->next_write_ns == 0 || now > out->next_write_ns + 100000000ull) {
            out->next_write_ns = now + dur_ns;
        } else {
            out->next_write_ns += dur_ns;
        }
        if (out->next_write_ns > now) {
            const uint64_t sleep_ns = out->next_write_ns - now;
            timespec req{
                static_cast<time_t>(sleep_ns / 1000000000ull),
                static_cast<long>(sleep_ns % 1000000000ull),
            };
            nanosleep(&req, nullptr);
        }
    }
    return static_cast<ssize_t>(bytes);
}

int OutGetRenderPosition(const audio_stream_out* s, uint32_t* dsp_frames) {
    (void)s;
    if (dsp_frames) *dsp_frames = 0;
    return 0;
}

int OutGetNextWriteTimestamp(const audio_stream_out* s, int64_t* timestamp) {
    (void)s;
    if (timestamp) *timestamp = 0;
    return 0;
}

int DevClose(hw_device_t* dev) {
    auto* adev = reinterpret_cast<RedroidAudioDevice*>(dev);
    if (adev) {
        if (adev->sock_fd >= 0) close(adev->sock_fd);
        delete adev;
    }
    return 0;
}

uint32_t DevGetSupportedDevices(const audio_hw_device* dev) {
    (void)dev;
    return AUDIO_DEVICE_OUT_SPEAKER;
}

int DevInitCheck(const audio_hw_device* dev) {
    (void)dev;
    return 0;
}

int DevSetVoiceVolume(audio_hw_device* dev, float volume) {
    (void)dev;
    (void)volume;
    return 0;
}

int DevSetMasterVolume(audio_hw_device* dev, float volume) {
    (void)dev;
    (void)volume;
    return 0;
}

int DevGetMasterVolume(audio_hw_device* dev, float* volume) {
    (void)dev;
    if (volume) *volume = 1.0f;
    return 0;
}

int DevSetMode(audio_hw_device* dev, audio_mode_t mode) {
    (void)dev;
    (void)mode;
    return 0;
}

int DevSetMicMute(audio_hw_device* dev, bool state) {
    (void)dev;
    (void)state;
    return 0;
}

int DevGetMicMute(const audio_hw_device* dev, bool* state) {
    (void)dev;
    if (state) *state = false;
    return 0;
}

int DevSetParameters(audio_hw_device* dev, const char* kv_pairs) {
    (void)dev;
    (void)kv_pairs;
    return 0;
}

char* DevGetParameters(const audio_hw_device* dev, const char* keys) {
    (void)dev;
    (void)keys;
    return strdup("");
}

size_t DevGetInputBufferSize(const audio_hw_device* dev, const audio_config* config) {
    (void)dev;
    (void)config;
    return 1024;
}

int DevOpenOutputStream(audio_hw_device* dev, audio_io_handle_t handle, audio_devices_t devices,
                        audio_output_flags_t flags, audio_config* config,
                        audio_stream_out** stream_out, const char* address) {
    (void)handle;
    (void)devices;
    (void)flags;
    (void)address;
    auto* adev = reinterpret_cast<RedroidAudioDevice*>(dev);
    auto* out = new RedroidStreamOut();
    out->dev = adev;
    out->stream.common.get_sample_rate = OutGetSampleRate;
    out->stream.common.set_sample_rate = OutSetSampleRate;
    out->stream.common.get_buffer_size = OutGetBufferSize;
    out->stream.common.get_channels = OutGetChannels;
    out->stream.common.get_format = OutGetFormat;
    out->stream.common.set_format = OutSetFormat;
    out->stream.common.standby = OutStandby;
    out->stream.common.dump = OutDump;
    out->stream.common.get_device = OutGetDevice;
    out->stream.common.set_device = OutSetDevice;
    out->stream.common.set_parameters = OutSetParameters;
    out->stream.common.get_parameters = OutGetParameters;
    out->stream.common.add_audio_effect = OutAddAudioEffect;
    out->stream.common.remove_audio_effect = OutRemoveAudioEffect;
    out->stream.get_latency = OutGetLatency;
    out->stream.set_volume = OutSetVolume;
    out->stream.write = OutWrite;
    out->stream.get_render_position = OutGetRenderPosition;
    out->stream.get_next_write_timestamp = OutGetNextWriteTimestamp;
    if (config) {
        if (config->sample_rate > 0) out->sample_rate = config->sample_rate;
        if (config->channel_mask != 0) out->channel_mask = config->channel_mask;
        if (config->format != AUDIO_FORMAT_DEFAULT) out->format = config->format;
        config->sample_rate = out->sample_rate;
        config->channel_mask = out->channel_mask;
        config->format = out->format;
        config->frame_size = audio_stream_out_frame_size(&out->stream);
    }
    *stream_out = &out->stream;
    ALOGI("opened output stream: rate=%u ch_mask=0x%x fmt=0x%x", out->sample_rate, out->channel_mask, out->format);
    return 0;
}

void DevCloseOutputStream(audio_hw_device* dev, audio_stream_out* stream_out) {
    (void)dev;
    delete reinterpret_cast<RedroidStreamOut*>(stream_out);
}

int ModuleOpen(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0) return -EINVAL;
    auto* adev = new (std::nothrow) RedroidAudioDevice();
    if (!adev) return -ENOMEM;
    adev->device.common.tag = HARDWARE_DEVICE_TAG;
    adev->device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    adev->device.common.module = const_cast<hw_module_t*>(module);
    adev->device.common.close = DevClose;
    adev->device.get_supported_devices = DevGetSupportedDevices;
    adev->device.init_check = DevInitCheck;
    adev->device.set_voice_volume = DevSetVoiceVolume;
    adev->device.set_master_volume = DevSetMasterVolume;
    adev->device.get_master_volume = DevGetMasterVolume;
    adev->device.set_mode = DevSetMode;
    adev->device.set_mic_mute = DevSetMicMute;
    adev->device.get_mic_mute = DevGetMicMute;
    adev->device.set_parameters = DevSetParameters;
    adev->device.get_parameters = DevGetParameters;
    adev->device.get_input_buffer_size = DevGetInputBufferSize;
    adev->device.open_output_stream = DevOpenOutputStream;
    adev->device.close_output_stream = DevCloseOutputStream;
    *device = &adev->device.common;
    return 0;
}

hw_module_methods_t g_module_methods = {
    .open = ModuleOpen,
};

} // namespace

extern "C" __attribute__((visibility("default"))) audio_module HMI = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION_0_0,
        .id = AUDIO_HARDWARE_MODULE_ID_PRIMARY,
        .name = "CloudPhone Redroid Audio Tap HAL",
        .author = "cloudphone-ultra",
        .methods = &g_module_methods,
    },
};
