// SPDX-License-Identifier: GPL-3.0-or-later
// Bass management for 6-channel 5.1 output ([audio] bass_management): a 4th-order Linkwitz-Riley crossover on each of
// the five main channels. The low bands are summed into the LFE channel and the mains keep the high bands. The LFE
// channel the game supplies passes through unfiltered and is summed with the redirected bass before soft clipping.
// The caller applies it only while the opened output is a verified 5.1 layout with an LFE channel.
// Channel order: FL, FR, FC, LFE, BL, BR (SDL3, the WAV channel mask 0x3F and XAudio2 mask 0x3F use this order;
// LFE is index 3).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "nxrt/audio_bass_opts.h"

namespace nxrt::audio {

class BassManager {
public:
    static constexpr uint32_t kChannels = 6, kLfe = 3;

    BassManager(double sample_rate, double crossover_hz, double level_db) {
        const double rate = (std::isfinite(sample_rate) && sample_rate > 0.0) ? sample_rate : 48000.0;
        const double hz = std::min(bass_crossover_hz_value(crossover_hz), rate * 0.45);
        const double db = bass_level_db_value(level_db);
        low_ = section(rate, hz, false);
        high_ = section(rate, hz, true);
        gain_ = std::pow(10.0, db / 20.0);
    }

    // Interleaved 5.1 frames, in place.
    void process(int16_t* pcm, size_t frames) {
        if (!pcm) return;
        for (size_t f = 0; f < frames; ++f, pcm += kChannels) {
            double low_sum = 0.0;
            for (uint32_t ch = 0; ch < kChannels; ++ch) {
                if (ch == kLfe) continue;
                auto& z = state_[ch];
                const double x = pcm[ch];
                low_sum += run(low_, z[1], run(low_, z[0], x));
                pcm[ch] = to_s16(run(high_, z[3], run(high_, z[2], x)));
            }
            const double added = low_sum * gain_;
            if (added != 0.0) pcm[kLfe] = to_s16(soft_clip(static_cast<double>(pcm[kLfe]) + added));
        }
        for (auto& ch : state_)      // silence must not decay into denormals
            for (auto& s : ch)
                for (double& z : s)
                    if (std::abs(z) < 1e-15) z = 0.0;
    }

private:
    struct Coeffs {
        double b0, b1, b2, a1, a2;
    };
    using State = std::array<double, 2>;

    // Second-order Butterworth section (RBJ cookbook); two in series make one side of the crossover.
    static Coeffs section(double rate, double hz, bool highpass) {
        const double w0 = 2.0 * 3.14159265358979323846 * hz / rate, c = std::cos(w0), alpha = std::sin(w0) / std::sqrt(2.0);
        const double a0 = 1.0 + alpha, b = (highpass ? 1.0 + c : 1.0 - c) / 2.0;
        return {b / a0, (highpass ? -2.0 : 2.0) * b / a0, b / a0, -2.0 * c / a0, (1.0 - alpha) / a0};
    }

    static double run(const Coeffs& c, State& z, double x) {
        const double y = c.b0 * x + z[0];
        z[0] = c.b1 * x - c.a1 * y + z[1];
        z[1] = c.b2 * x - c.a2 * y;
        return y;
    }

    // Five channels of bass can exceed one: linear up to the knee, then a smooth approach to full scale.
    static double soft_clip(double x) {
        if (!std::isfinite(x)) return 0.0;
        constexpr double kKnee = 26000.0, kRange = 32767.0 - kKnee;
        const double m = std::abs(x);
        return m <= kKnee ? x : std::copysign(kKnee + kRange * std::tanh((m - kKnee) / kRange), x);
    }

    static int16_t to_s16(double x) {
        if (!std::isfinite(x)) return 0;
        return static_cast<int16_t>(std::lround(std::clamp(x, -32768.0, 32767.0)));
    }

    Coeffs low_, high_;
    double gain_;
    std::array<std::array<State, 4>, kChannels> state_{};
};

}  // namespace nxrt::audio
