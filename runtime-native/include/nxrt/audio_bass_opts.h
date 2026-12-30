// SPDX-License-Identifier: GPL-3.0-or-later
// Option ranges for [audio] bass management, shared by the output layer (src/services/audio_bass.cpp) and the
// F1 Audio page (src/gfx/play/play_ui.cpp).
#pragma once
#include <algorithm>
#include <cmath>

namespace nxrt::audio {

constexpr double kBassCrossoverDefaultHz = 120.0;
constexpr double kBassCrossoverMinHz = 40.0;
constexpr double kBassCrossoverMaxHz = 250.0;
constexpr double kBassLevelDefaultDb = -10.0;
constexpr double kBassLevelMinDb = -20.0;
constexpr double kBassLevelMaxDb = 6.0;

// A non-finite value takes the default; a finite value is clamped to the documented range.
inline double bass_crossover_hz_value(double v) {
    if (!std::isfinite(v)) return kBassCrossoverDefaultHz;
    return std::clamp(v, kBassCrossoverMinHz, kBassCrossoverMaxHz);
}

inline double bass_level_db_value(double v) {
    if (!std::isfinite(v)) return kBassLevelDefaultDb;
    return std::clamp(v, kBassLevelMinDb, kBassLevelMaxDb);
}

inline int bass_crossover_hz_step(double v) {
    return static_cast<int>(std::lround(bass_crossover_hz_value(v)));
}

inline int bass_level_db_step(double v) {
    return static_cast<int>(std::lround(bass_level_db_value(v)));
}

}  // namespace nxrt::audio
