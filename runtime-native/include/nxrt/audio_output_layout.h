// SPDX-License-Identifier: GPL-3.0-or-later
// Pure output-layout guards for [audio] bass management on XAudio2. The SDL3 guards are in audio_sdl_opts.h.
#pragma once
#include <cstdint>

namespace nxrt::audio {

// Windows SPEAKER_5POINT1 (FL FR FC LFE BL BR) and SPEAKER_5POINT1_SURROUND (FL FR FC LFE SL SR).
constexpr uint32_t kXAudio2Mask51 = 0x3Fu;
constexpr uint32_t kXAudio2Mask51Surround = 0x60Fu;

// Only the two standard 5.1 layouts carry an LFE channel at the expected position. Stereo, missing LFE,
// 7.1, unknown and mixed masks fail closed.
inline bool xaudio2_mask_is_51(uint32_t mask) {
    return mask == kXAudio2Mask51 || mask == kXAudio2Mask51Surround;
}

// True only after a successful open of a 6-channel source whose mastering voice reported a standard 5.1 mask.
// A failed open, failed mask query, stereo source or other device layout stays off.
inline bool xaudio2_output_is_51_with_lfe(uint32_t source_channels, bool open_ok, bool mask_query_ok, uint32_t mask) {
    return open_ok && mask_query_ok && source_channels == 6 && xaudio2_mask_is_51(mask);
}

}  // namespace nxrt::audio
