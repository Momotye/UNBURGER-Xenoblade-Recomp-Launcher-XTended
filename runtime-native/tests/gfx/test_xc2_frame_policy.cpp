// SPDX-License-Identifier: GPL-3.0-or-later
#include "test_framework.h"

#include "../../games/xc2ns2/xc2_frame_policy.h"

NXTEST_GROUP(gfx_xc2_frame_policy)

namespace {
using nxrt::games::xc2ns2::TransitionGate;
using nxrt::games::xc2ns2::active_frame_hz;
using nxrt::games::xc2ns2::gameplay_state_fresh;
using nxrt::games::xc2ns2::gameplay_state_ready;
using nxrt::games::xc2ns2::kGameplayFreshMs;
using nxrt::games::xc2ns2::kGameplayStableMs;
using nxrt::games::xc2ns2::pack_gameplay_state;
using nxrt::games::xc2ns2::requested_frame_hz;

int gameplay_cap(int f1_limit, bool movie_or_cutscene, int cutscene_limit, bool game_menu) {
    return active_frame_hz(f1_limit, true, true, movie_or_cutscene, cutscene_limit, game_menu);
}

int held_cap(int f1_limit, bool movie_or_cutscene, int cutscene_limit, bool game_menu) {
    return active_frame_hz(f1_limit, true, false, movie_or_cutscene, cutscene_limit, game_menu);
}
}  // namespace

NXTEST(requested_rate_mapping) {
    CHECK_EQ(requested_frame_hz(30), 30);
    CHECK_EQ(requested_frame_hz(31), 31);
    CHECK_EQ(requested_frame_hz(60), 60);
    CHECK_EQ(requested_frame_hz(90), 90);
    CHECK_EQ(requested_frame_hz(120), 120);
    CHECK_EQ(requested_frame_hz(165), 165);
    CHECK_EQ(requested_frame_hz(175), 175);
    CHECK_EQ(requested_frame_hz(240), 240);
    CHECK_EQ(requested_frame_hz(29), 60);
    CHECK_EQ(requested_frame_hz(241), 60);
    CHECK_EQ(requested_frame_hz(0), 60);
    CHECK_EQ(requested_frame_hz(-1), 60);
    CHECK_EQ(requested_frame_hz(-240), 60);
    CHECK_EQ(requested_frame_hz(1000), 60);
}

NXTEST(old_launcher_rate_not_used) {
    // A saved launcher rate such as 165 is not an input to the policy, so F1=120 controls the scene.
    CHECK_EQ(active_frame_hz(120, false, false, false, 0, false), 60);
    CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
    CHECK_EQ(gameplay_cap(120, true, 60, false), 60);
    CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
    CHECK_EQ(gameplay_cap(-1, false, 0, false), 60);
}

NXTEST(f1_change_during_cutscene) {
    CHECK_EQ(gameplay_cap(120, false, 60, false), 120);
    CHECK_EQ(gameplay_cap(120, true, 60, false), 60);
    CHECK_EQ(gameplay_cap(175, true, 60, false), 60);
    CHECK_EQ(gameplay_cap(175, false, 60, false), 175);
    CHECK_EQ(gameplay_cap(175, true, 90, false), 90);
    CHECK_EQ(gameplay_cap(175, true, 0, false), 175);
}

NXTEST(menu_transitions_and_overlap) {
    CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
    CHECK_EQ(gameplay_cap(120, false, 0, true), 60);
    CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
    CHECK_EQ(gameplay_cap(240, false, 0, true), 60);
    CHECK_EQ(gameplay_cap(30, false, 0, true), 30);
    CHECK_EQ(gameplay_cap(240, true, 40, true), 40);
    CHECK_EQ(gameplay_cap(240, true, 90, true), 60);
    CHECK_EQ(gameplay_cap(240, true, 30, true), 30);
    CHECK_EQ(gameplay_cap(120, true, 120, true), 60);
    CHECK_EQ(gameplay_cap(30, true, 120, true), 30);
    CHECK_EQ(gameplay_cap(240, true, 0, true), 60);
    CHECK_EQ(gameplay_cap(240, true, 90, false), 90);
}

NXTEST(rate_values_90_165_175_240) {
    const int rates[] = {90, 165, 175, 240};
    for (int rate : rates) {
        CHECK_EQ(requested_frame_hz(rate), rate);
        CHECK_EQ(gameplay_cap(rate, false, 0, false), rate);
        CHECK_EQ(gameplay_cap(rate, true, 0, false), rate);
        CHECK_EQ(gameplay_cap(rate, false, 0, true), 60);
        CHECK_EQ(gameplay_cap(rate, true, 60, false), 60);
        CHECK_EQ(held_cap(rate, false, 0, false), 60);
    }
}

NXTEST(readiness_fallback) {
    CHECK_EQ(active_frame_hz(240, false, true, false, 0, false), 60);
    CHECK_EQ(active_frame_hz(30, false, true, false, 0, false), 60);
    CHECK_EQ(active_frame_hz(-1, false, true, false, 0, false), 60);
    CHECK_EQ(active_frame_hz(240, false, false, true, 30, true), 60);
    CHECK_EQ(active_frame_hz(120, false, true, true, 120, false), 60);
    CHECK_EQ(active_frame_hz(240, true, true, false, 0, false), 240);
}

NXTEST(cutscene_limits_zero_lower_and_non_raising) {
    CHECK_EQ(gameplay_cap(120, true, 0, false), 120);
    CHECK_EQ(gameplay_cap(240, true, 0, false), 240);
    CHECK_EQ(gameplay_cap(120, true, -1, false), 120);
    CHECK_EQ(gameplay_cap(120, true, -60, false), 120);
    CHECK_EQ(gameplay_cap(240, true, 175, false), 175);
    CHECK_EQ(gameplay_cap(240, true, 90, false), 90);
    CHECK_EQ(gameplay_cap(120, true, 175, false), 120);
    CHECK_EQ(gameplay_cap(30, true, 175, false), 30);
    CHECK_EQ(gameplay_cap(60, true, 175, false), 60);
    CHECK_EQ(gameplay_cap(120, true, 240, false), 120);
    // The gameplay hold caps above 60 first, so an explicit higher cutscene limit cannot raise it,
    // while an explicit lower cutscene limit remains in effect.
    CHECK_EQ(held_cap(175, true, 175, false), 60);
    CHECK_EQ(held_cap(175, true, 60, false), 60);
    CHECK_EQ(held_cap(175, true, 45, false), 45);
    CHECK_EQ(held_cap(30, true, 175, false), 30);
}

NXTEST(repeated_open_sequences_stable) {
    for (int i = 0; i < 50; ++i) {
        CHECK_EQ(held_cap(120, false, 0, false), 60);
        CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
        CHECK_EQ(gameplay_cap(120, true, 60, false), 60);
        CHECK_EQ(gameplay_cap(175, true, 60, false), 60);
        CHECK_EQ(gameplay_cap(175, false, 0, false), 175);
        CHECK_EQ(gameplay_cap(175, false, 0, true), 60);
        CHECK_EQ(gameplay_cap(30, false, 0, true), 30);
        CHECK_EQ(gameplay_cap(240, true, 0, false), 240);
    }
}

NXTEST(gameplay_gate_title_unknown_to_field) {
    // Title, boot and unknown signals keep the gameplay gate closed even without a menu or movie.
    CHECK_EQ(held_cap(175, false, 0, false), 60);
    CHECK_EQ(held_cap(175, true, 60, false), 60);
    CHECK_EQ(held_cap(175, false, 0, true), 60);
    CHECK_EQ(held_cap(60, false, 0, false), 60);
    CHECK_EQ(held_cap(30, false, 0, false), 30);

    TransitionGate gate;
    CHECK_EQ(gate.update(false, 1000, kGameplayStableMs), false);
    CHECK_EQ(held_cap(175, false, 0, false), 60);
    // First valid field sample starts the stable window but keeps the cap.
    CHECK_EQ(gate.update(true, 2000, kGameplayStableMs), false);
    CHECK_EQ(held_cap(175, false, 0, false), 60);
    CHECK_EQ(gate.update(true, 2000 + kGameplayStableMs - 1, kGameplayStableMs), false);
    CHECK_EQ(held_cap(175, false, 0, false), 60);
    CHECK_EQ(gate.update(true, 2000 + kGameplayStableMs, kGameplayStableMs), true);
    CHECK_EQ(gameplay_cap(175, false, 0, false), 175);
}

NXTEST(field_menu_return_resumes_latest_request) {
    CHECK_EQ(gameplay_cap(175, false, 0, true), 60);
    CHECK_EQ(gameplay_cap(120, false, 0, true), 60);
    CHECK_EQ(gameplay_cap(175, false, 0, false), 175);
    CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
    CHECK_EQ(gameplay_cap(30, false, 0, true), 30);
    CHECK_EQ(gameplay_cap(30, false, 0, false), 30);
}

NXTEST(theater_scene_no_field_remains_capped) {
    // A menu-selected scene without field gameplay signals stays capped; the probe does not use
    // an Event Theater identifier.
    CHECK_EQ(held_cap(175, false, 0, true), 60);
    CHECK_EQ(held_cap(175, true, 60, false), 60);
    CHECK_EQ(held_cap(175, true, 175, false), 60);
    CHECK_EQ(held_cap(175, false, 0, false), 60);
    CHECK_EQ(held_cap(120, false, 0, false), 60);
    CHECK_EQ(held_cap(60, false, 0, false), 60);
    CHECK_EQ(held_cap(30, false, 0, false), 30);
    CHECK_EQ(held_cap(-1, false, 0, false), 60);
    // A scene followed by another selection menu stays capped; returning to field requires a fresh stable window.
    TransitionGate gate;
    gate.update(true, 1000, kGameplayStableMs);
    CHECK_EQ(gate.update(true, 1000 + kGameplayStableMs, kGameplayStableMs), true);
    CHECK_EQ(gate.update(false, 4000, kGameplayStableMs), false);
    CHECK_EQ(held_cap(175, true, 175, true), 60);
    CHECK_EQ(gate.update(true, 5000, kGameplayStableMs), false);
    CHECK_EQ(held_cap(175, false, 0, false), 60);
}

NXTEST(cutscene_exit_loading_then_playable) {
    TransitionGate gate;
    CHECK_EQ(gate.update(true, 0, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, kGameplayStableMs, kGameplayStableMs), true);
    // Cutscene exit lands in loading with invalid field signals; the stable marker resets.
    CHECK_EQ(gate.update(false, kGameplayStableMs + 10, kGameplayStableMs), false);
    CHECK_EQ(gate.update(false, kGameplayStableMs + 500, kGameplayStableMs), false);
    // The field becomes readable again; the cap holds through the full stable window.
    CHECK_EQ(gate.update(true, kGameplayStableMs + 1000, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 2 * kGameplayStableMs + 999, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 3 * kGameplayStableMs, kGameplayStableMs), true);
    CHECK_EQ(gameplay_cap(175, false, 0, false), 175);
}

NXTEST(battle_keeps_high_rate) {
    // Battle is ordinary field gameplay in the probe; no menu, movie or cutscene cap applies.
    CHECK_EQ(gameplay_cap(175, false, 0, false), 175);
    CHECK_EQ(gameplay_cap(240, false, 0, false), 240);
    CHECK_EQ(gameplay_cap(120, true, 0, false), 120);
}

NXTEST(requested_values_during_hold_and_f1_change) {
    const int held_expected[][2] = {{30, 30}, {60, 60}, {120, 60}, {175, 60}, {240, 60}};
    for (const auto& row : held_expected) {
        CHECK_EQ(held_cap(row[0], false, 0, false), row[1]);
        CHECK_EQ(held_cap(row[0], false, 0, true), row[1] == 30 ? 30 : 60);
    }
    // F1 changes while the hold is active do not shorten it; the release uses the latest request.
    TransitionGate gate;
    CHECK_EQ(gate.update(false, 0, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 100, kGameplayStableMs), false);
    CHECK_EQ(held_cap(60, false, 0, false), 60);
    CHECK_EQ(held_cap(175, false, 0, false), 60);
    CHECK_EQ(held_cap(120, false, 0, false), 60);
    CHECK_EQ(held_cap(30, false, 0, false), 30);
    CHECK_EQ(gate.update(true, 100 + kGameplayStableMs, kGameplayStableMs), true);
    CHECK_EQ(gameplay_cap(120, false, 0, false), 120);
    CHECK_EQ(gameplay_cap(175, false, 0, false), 175);
}

NXTEST(transition_gate_lapses_and_flapping) {
    TransitionGate gate;
    CHECK_EQ(gate.update(true, 100, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 100 + kGameplayStableMs, kGameplayStableMs), true);
    // A single invalid sample drops the latch and restarts the stable window.
    CHECK_EQ(gate.update(false, 5000, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 5100, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 5100 + kGameplayStableMs - 1, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 5100 + kGameplayStableMs, kGameplayStableMs), true);
    // A lapse clears both the window and the latch, matching an unobserved applet tick.
    gate.lapse();
    CHECK_EQ(gate.valid_since_ms, -1);
    CHECK_EQ(gate.ready, false);
    CHECK_EQ(gate.update(true, 9000, kGameplayStableMs), false);
    CHECK_EQ(gate.update(true, 9000 + kGameplayStableMs, kGameplayStableMs), true);
    // Shorter stable windows only apply when the caller asks for them; the default window is
    // bounded and at least the 2.5 s continuous gameplay policy.
    TransitionGate custom;
    CHECK_EQ(custom.update(true, 0, 250), false);
    CHECK_EQ(custom.update(true, 250, 250), true);
    CHECK(kGameplayStableMs >= 2500);
    CHECK(kGameplayStableMs <= 5000);
    CHECK(kGameplayFreshMs <= 500);
}

NXTEST(packed_state_freshness_and_stopped_applet) {
    CHECK_EQ(gameplay_state_fresh(0, 1000, kGameplayFreshMs), false);
    CHECK_EQ(gameplay_state_ready(0, 1000, kGameplayFreshMs), false);
    CHECK_EQ(pack_gameplay_state(true, 0), 0);
    CHECK_EQ(pack_gameplay_state(true, -5), 0);

    const uint64_t ready = pack_gameplay_state(true, 1000);
    const uint64_t held = pack_gameplay_state(false, 1000);
    CHECK_EQ(gameplay_state_fresh(ready, 1000, kGameplayFreshMs), true);
    CHECK_EQ(gameplay_state_ready(ready, 1000, kGameplayFreshMs), true);
    CHECK_EQ(gameplay_state_ready(ready, 1000 + kGameplayFreshMs, kGameplayFreshMs), true);
    CHECK_EQ(gameplay_state_ready(ready, 1000 + kGameplayFreshMs + 1, kGameplayFreshMs), false);
    CHECK_EQ(gameplay_state_fresh(held, 1000, kGameplayFreshMs), true);
    CHECK_EQ(gameplay_state_ready(held, 1000, kGameplayFreshMs), false);
    // A sample with a future timestamp is rejected rather than trusted.
    CHECK_EQ(gameplay_state_ready(ready, 999, kGameplayFreshMs), false);

    // When the applet tick stops, the snapshot ages out and the frame boundary returns to the held cap.
    const int64_t stopped_at = 1000 + kGameplayFreshMs + 1;
    const bool fresh = gameplay_state_ready(ready, stopped_at, kGameplayFreshMs);
    CHECK_EQ(active_frame_hz(175, true, fresh, false, 0, false), 60);
    CHECK_EQ(active_frame_hz(30, true, fresh, false, 0, false), 30);
}
