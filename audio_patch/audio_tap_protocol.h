// audio_tap_protocol.h
// Shared wire protocol for low-CPU audio PCM tap from Android Audio HAL
// to host cloudphone_agent (zero polling, no in-HAL encoding).
#pragma once

#include <stdint.h>

namespace audiotap {

static constexpr const char* kDefaultAudioSockPath = "/data/local/tmp/audio_pcm.sock";
static constexpr uint32_t kAudioTapMagic = 0x41544150u; // "ATAP"
static constexpr uint32_t kAudioTapVersion = 1u;

struct __attribute__((packed)) AudioPacketHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t format;      // 1 = s16le
    uint32_t payload_bytes;
    uint64_t seq;
};

} // namespace audiotap
