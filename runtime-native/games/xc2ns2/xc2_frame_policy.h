// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade 2 frame-rate policy for the Nintendo Switch 2 Edition.
//
// The F1 frame limit selects the requested rate: 30 through 240 Hz are used as given and any
// other value, including 0 and -1, selects 60 Hz. When the game is not ready, the active rate is
// 60 Hz. Requests above 60 Hz are deliberately capped at 60 Hz outside detected gameplay; the
// cap lifts only after fresh gameplay signals have been valid continuously for 2.5 s. A game
// menu also caps at 60 Hz. A movie or cutscene applies cutscene_limit when it is greater than 0,
// including a cap below 60 Hz. No cap raises a lower request, so 30 Hz stays 30 Hz. No specific
// Event Theater identifier is assumed; a scene stays capped while the verified gameplay signals
// are absent or not fresh.
#pragma once

#include <cstdint>

namespace nxrt::games::xc2ns2 {

// Gameplay must stay valid continuously for this long before a request above 60 Hz is released.
// Any invalid sample restarts the window.
constexpr int64_t kGameplayStableMs = 2500;

// A published gameplay sample older than this is treated as absent, so a stopped GameApplet tick
// cannot leave the cap released.
constexpr int64_t kGameplayFreshMs = 250;

inline int requested_frame_hz(int f1_limit) {
    return f1_limit >= 30 && f1_limit <= 240 ? f1_limit : 60;
}

inline int active_frame_hz(int f1_limit, bool ready, bool gameplay_ready, bool movie_or_cutscene,
                           int cutscene_limit, bool game_menu) {
    if (!ready) return 60;
    int active = requested_frame_hz(f1_limit);
    if (!gameplay_ready && active > 60) active = 60;
    if (game_menu && active > 60) active = 60;
    if (movie_or_cutscene && cutscene_limit > 0 && active > cutscene_limit) active = cutscene_limit;
    return active;
}

// Holds the >60 Hz release until raw gameplay stays valid for stable_ms without a break.
struct TransitionGate {
    int64_t valid_since_ms = -1;
    bool ready = false;

    bool update(bool gameplay_valid, int64_t now_ms, int64_t stable_ms) {
        if (!gameplay_valid) {
            lapse();
            return ready;
        }
        if (valid_since_ms < 0) {
            valid_since_ms = now_ms;
            ready = false;
            return ready;
        }
        if (!ready && now_ms >= valid_since_ms && now_ms - valid_since_ms >= stable_ms) ready = true;
        return ready;
    }

    void lapse() {
        valid_since_ms = -1;
        ready = false;
    }
};

// Packed snapshot published by the GameApplet tick and read at the frame boundary. Bit 0 marks a
// present sample, bit 1 marks stable gameplay, and the upper bits hold the monotonic millisecond
// timestamp.
inline uint64_t pack_gameplay_state(bool gameplay_ready, int64_t stamp_ms) {
    if (stamp_ms <= 0) return 0;
    return (static_cast<uint64_t>(stamp_ms) << 8) | (gameplay_ready ? 2ull : 0ull) | 1ull;
}

inline bool gameplay_state_fresh(uint64_t packed, int64_t now_ms, int64_t fresh_ms) {
    if ((packed & 1ull) == 0) return false;
    const int64_t stamp_ms = static_cast<int64_t>(packed >> 8);
    if (stamp_ms <= 0 || now_ms < stamp_ms) return false;
    return now_ms - stamp_ms <= fresh_ms;
}

inline bool gameplay_state_ready(uint64_t packed, int64_t now_ms, int64_t fresh_ms) {
    return gameplay_state_fresh(packed, now_ms, fresh_ms) && (packed & 2ull) != 0;
}

}  // namespace nxrt::games::xc2ns2
