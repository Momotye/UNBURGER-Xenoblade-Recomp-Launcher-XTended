// SPDX-License-Identifier: GPL-3.0-or-later
// Pure option and output-layout helpers for the Linux SDL3 audio sink ([audio] sdl_preroll_ms, sdl_headroom_ms,
// gain-change filtering and the current 5.1/LFE layout guards).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nxrt::audio {

constexpr int64_t kSdlPrerollDefaultMs = 24;
constexpr int64_t kSdlPrerollMaxMs = 80;
constexpr int64_t kSdlHeadroomDefaultMs = 64;
constexpr int64_t kSdlHeadroomMaxMs = 160;
constexpr float kSdlGainEpsilon = 1e-4f;

inline int64_t sdl_preroll_ms_clamped(int64_t ms) {
    return std::clamp(ms, int64_t{0}, kSdlPrerollMaxMs);
}

inline int64_t sdl_headroom_ms_clamped(int64_t ms) {
    return std::clamp(ms, int64_t{0}, kSdlHeadroomMaxMs);
}

// Converts milliseconds to frames at sample_rate, rounding down. Non-positive input gives 0; large input saturates.
inline uint32_t sdl_frames_for_ms(uint32_t sample_rate, int64_t ms) {
    if (sample_rate == 0 || ms <= 0) return 0;
    const uint64_t duration = static_cast<uint64_t>(ms);
    if (duration > 0xFFFFFFFFull * 1000ull / sample_rate) return 0xFFFFFFFFu;
    return static_cast<uint32_t>(static_cast<uint64_t>(sample_rate) * duration / 1000ull);
}

inline uint32_t sdl_preroll_frames(uint32_t sample_rate, int64_t ms) {
    return sdl_frames_for_ms(sample_rate, sdl_preroll_ms_clamped(ms));
}

// Guest-visible queue level: the raw device queue minus the hidden headroom, never below zero.
inline uint32_t sdl_guest_queued_frames(uint32_t raw_frames, uint32_t headroom_frames) {
    return raw_frames > headroom_frames ? raw_frames - headroom_frames : 0u;
}

// Total raw queue the sink fills with silence on open and after an underrun: hidden headroom plus pre-roll.
inline uint32_t sdl_initial_silence_frames(uint32_t headroom_frames, uint32_t preroll_frames) {
    const uint64_t sum = static_cast<uint64_t>(headroom_frames) + static_cast<uint64_t>(preroll_frames);
    return static_cast<uint32_t>(std::min<uint64_t>(sum, 0xFFFFFFFFull));
}

inline bool sdl_gain_changed(float gain, float last) {
    return std::fabs(gain - last) > kSdlGainEpsilon;
}

// Facts about the currently opened SDL3 output. SDL's OpenAudioDeviceStream spec is the application side only;
// the bound logical device and the stream output decide the actual layout.
struct SdlLayoutFacts {
    uint32_t requested_channels = 0;
    bool resolved_device_format_ok = false;
    uint32_t resolved_device_channels = 0;
    bool opened_device_present = false;
    bool device_format_ok = false;
    uint32_t opened_device_channels = 0;
    bool stream_format_ok = false;
    uint32_t stream_input_channels = 0;
    uint32_t stream_output_channels = 0;
};

// True only when the application requested 6 channels, the resolved playback device and opened logical device
// both report 6 channels, and the stream input/output formats are 6-channel. Unknown, missing-device, stereo,
// headphone, downmixed and other layouts stay off; channel maps are checked separately.
inline bool sdl_layout_is_51(const SdlLayoutFacts& f) {
    return f.requested_channels == 6 && f.resolved_device_format_ok && f.resolved_device_channels == 6 &&
           f.opened_device_present && f.device_format_ok && f.opened_device_channels == 6 &&
           f.stream_format_ok && f.stream_input_channels == 6 && f.stream_output_channels == 6;
}

// SDL returns NULL for the default identity map, which keeps the 5.1 order FL, FR, FC, LFE, BL, BR with LFE at
// index 3. A NULL with an SDL error is unverified and fails closed. A returned map is accepted only when it has
// six entries and entry 3 still maps to 3.
inline bool sdl_channel_map_preserves_lfe(const int* map, int count, bool query_error = false) {
    if (!map) return !query_error;
    return count == 6 && map[3] == 3;
}

}  // namespace nxrt::audio
