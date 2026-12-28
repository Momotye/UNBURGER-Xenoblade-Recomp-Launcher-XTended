// SPDX-License-Identifier: GPL-3.0-or-later
// Pure option helpers for the Linux SDL3 audio sink ([audio] sdl_preroll_ms, sdl_headroom_ms and gain-change filtering).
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

}  // namespace nxrt::audio
