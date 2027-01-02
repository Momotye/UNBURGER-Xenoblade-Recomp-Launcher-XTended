// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-rate diagnostics: the production cap and present-interval rules, the limiter effective rule, the sampler
// state machine and the diagnostic log formats.
#include "test_framework.h"

#include <cmath>
#include <cstdio>
#include <string>

#include "fps_diag.h"
#include "nxrt/frame_limiter.h"

NXTEST_GROUP(gfx_fps_diag)

namespace {

using namespace nxrt::gfx;

bool approx_eq(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

FrameCapInputs cap_input(int fps_cap, bool vsync, bool vsync_cap, double refresh) {
    FrameCapInputs i;
    i.fps_cap = fps_cap;
    i.vsync = vsync;
    i.vsync_cap = vsync_cap;
    i.display_refresh_hz = refresh;
    return i;
}

FrameRateSamplerInputs sampler_input(uint64_t end_ns, bool followups = true) {
    FrameRateSamplerInputs in;
    in.end_ns = end_ns;
    in.submitted = true;
    in.followups = followups;
    in.limiter_target = 120.0;
    in.limiter_game = 60.0;
    in.limiter_effective = 60.0;
    in.present_mode_actual = 2;
    in.present_mode_requested = 1;
    return in;
}

FrameRateSampleDecision feed_fresh_submissions(FrameRateSamplerState& state, FrameRateSamplerInputs in, uint64_t first_end_ns,
                                               uint64_t step_ns) {
    FrameRateSampleDecision last;
    for (uint32_t i = 0; i < kFrameRateSamplePresents; ++i) {
        in.again = false;
        in.submitted = true;
        in.end_ns = first_end_ns + i * step_ns;
        const FrameRateSampleDecision d = frame_rate_sampler_observe(state, in);
        if (i + 1 < kFrameRateSamplePresents) CHECK(!d.emit);
        else CHECK(d.emit);
        CHECK_EQ(state.fresh_presents, i + 1);
        if (d.emit) last = d;
    }
    return last;
}

}  // namespace

NXTEST(auto_follows_refresh_without_vsync) {
    for (double hz : {60.0, 90.0, 120.0, 144.0}) {
        const FrameCapDecision d = resolve_frame_cap(cap_input(-1, false, true, hz), FrameCapPhase::Live);
        CHECK_MSG(approx_eq(d.target_fps, hz), "auto without vsync must use the refresh rate");
        CHECK(d.requested_auto);
        CHECK(!d.requested_unlimited);
        CHECK(d.refresh_known);
        CHECK(!d.auto_without_refresh);
        CHECK(!d.vsync_cap_applied);
        CHECK(!d.is_vsync_limit);
    }
}

NXTEST(auto_without_known_refresh_is_unlimited) {
    const FrameCapDecision d = resolve_frame_cap(cap_input(-1, false, true, 0.0), FrameCapPhase::Live);
    CHECK(approx_eq(d.target_fps, 0.0));
    CHECK(d.requested_auto);
    CHECK(!d.refresh_known);
    CHECK(d.auto_without_refresh);
}

NXTEST(explicit_caps_without_vsync) {
    for (int cap : {0, 30, 60, 90, 120}) {
        const FrameCapDecision d = resolve_frame_cap(cap_input(cap, false, true, 60.0), FrameCapPhase::Live);
        CHECK_MSG(approx_eq(d.target_fps, static_cast<double>(cap)), "an explicit cap without vsync must stay as set");
        CHECK_EQ(d.requested_unlimited, cap == 0);
        CHECK(!d.requested_auto);
        CHECK(!d.vsync_cap_applied);
    }
}

NXTEST(vsync_cap_applies_at_or_above_refresh) {
    for (double hz : {60.0, 90.0, 120.0, 144.0}) {
        const FrameCapDecision auto_d = resolve_frame_cap(cap_input(-1, true, true, hz), FrameCapPhase::Live);
        CHECK_MSG(approx_eq(auto_d.target_fps, hz * 0.9995), "auto with vsync and vsync_cap must sit just under refresh");
        CHECK(auto_d.vsync_cap_applied);
        CHECK(auto_d.is_vsync_limit);
        const FrameCapDecision eq = resolve_frame_cap(cap_input(static_cast<int>(hz), true, true, hz), FrameCapPhase::Live);
        CHECK_MSG(approx_eq(eq.target_fps, hz * 0.9995), "a cap equal to refresh with vsync must use the vsync cap");
        CHECK(eq.vsync_cap_applied);
    }
    // 59.97 vs 60 at a 60 Hz refresh: auto or an explicit cap at or above refresh sits at 59.97, not 60.
    const FrameCapDecision auto60 = resolve_frame_cap(cap_input(-1, true, true, 60.0), FrameCapPhase::Live);
    CHECK_MSG(approx_eq(auto60.target_fps, 59.97, 1e-4), "60 Hz with vsync_cap resolves to 59.97 fps");
    CHECK(std::fabs(auto60.target_fps - 60.0) > 0.02);
    const FrameCapDecision high120 = resolve_frame_cap(cap_input(120, true, true, 120.0), FrameCapPhase::Live);
    CHECK_MSG(approx_eq(high120.target_fps, 119.94, 1e-4), "120 Hz with vsync_cap resolves to 119.94 fps");
    const FrameCapDecision high144 = resolve_frame_cap(cap_input(144, true, true, 144.0), FrameCapPhase::Live);
    CHECK_MSG(approx_eq(high144.target_fps, 143.928, 1e-4), "144 Hz with vsync_cap resolves to 143.928 fps");
    // 59.97 vs 60 at a 59.97 Hz refresh: an explicit 59 stays 59, while auto sits just under the refresh.
    const FrameCapDecision below_refresh = resolve_frame_cap(cap_input(59, true, true, 59.97), FrameCapPhase::Live);
    CHECK(approx_eq(below_refresh.target_fps, 59.0));
    CHECK(!below_refresh.vsync_cap_applied);
    const FrameCapDecision auto_ntsc = resolve_frame_cap(cap_input(-1, true, true, 59.97), FrameCapPhase::Live);
    CHECK(approx_eq(auto_ntsc.target_fps, 59.97 * 0.9995, 1e-4));
    CHECK(auto_ntsc.vsync_cap_applied);
    // An explicit cap below 60 Hz refresh, and 60 and above at 60 Hz.
    const FrameCapDecision below = resolve_frame_cap(cap_input(59, true, true, 60.0), FrameCapPhase::Live);
    CHECK(approx_eq(below.target_fps, 59.0));
    CHECK(!below.vsync_cap_applied);
    const FrameCapDecision at = resolve_frame_cap(cap_input(60, true, true, 60.0), FrameCapPhase::Live);
    CHECK(approx_eq(at.target_fps, 60.0 * 0.9995));
    const FrameCapDecision low_30 = resolve_frame_cap(cap_input(30, true, true, 60.0), FrameCapPhase::Live);
    CHECK(approx_eq(low_30.target_fps, 30.0));
    const FrameCapDecision high_120 = resolve_frame_cap(cap_input(120, true, true, 60.0), FrameCapPhase::Live);
    CHECK(approx_eq(high_120.target_fps, 60.0 * 0.9995));
    // Explicit unlimited with vsync stays unlimited before the vsync cap is considered.
    const FrameCapDecision unlimited = resolve_frame_cap(cap_input(0, true, true, 60.0), FrameCapPhase::Live);
    CHECK(approx_eq(unlimited.target_fps, 0.0));
    CHECK(unlimited.requested_unlimited);
    CHECK(!unlimited.vsync_cap_applied);
    // Unknown refresh with an explicit positive cap leaves the cap as set.
    const FrameCapDecision unknown_cap = resolve_frame_cap(cap_input(120, true, true, 0.0), FrameCapPhase::Live);
    CHECK_MSG(approx_eq(unknown_cap.target_fps, 120.0), "an explicit cap with unknown refresh stays at its value");
    CHECK(!unknown_cap.refresh_known);
    CHECK(!unknown_cap.vsync_cap_applied);
}

NXTEST(vsync_cap_off_removes_the_vsync_limit) {
    for (int cap : {-1, 60, 90, 120}) {
        const FrameCapDecision d = resolve_frame_cap(cap_input(cap, true, false, 60.0), FrameCapPhase::Live);
        CHECK_MSG(approx_eq(d.target_fps, 0.0), "without vsync_cap a cap at or above refresh must leave the limiter unlimited");
        CHECK(!d.vsync_cap_applied);
        CHECK(!d.is_vsync_limit);
    }
    const FrameCapDecision below = resolve_frame_cap(cap_input(30, true, false, 60.0), FrameCapPhase::Live);
    CHECK(approx_eq(below.target_fps, 30.0));
    // Unknown refresh with an explicit cap below the (unknown) refresh leaves the cap in place.
    const FrameCapDecision unknown = resolve_frame_cap(cap_input(60, true, false, 0.0), FrameCapPhase::Live);
    CHECK(approx_eq(unknown.target_fps, 60.0));
    CHECK(!unknown.vsync_cap_applied);
    const FrameCapDecision unknown_auto = resolve_frame_cap(cap_input(-1, true, true, 0.0), FrameCapPhase::Live);
    CHECK_MSG(approx_eq(unknown_auto.target_fps, 0.0), "auto with unknown refresh must stay unlimited");
    CHECK(unknown_auto.auto_without_refresh);
}

NXTEST(steps_at_frame_limit_matrix) {
    FrameCapInputs in;
    in.steps_at_frame_limit = true;
    in.high_rate_ready = true;
    for (int cap : {-1, 0, 60}) {
        in.fps_cap = cap;
        const FrameCapDecision d = resolve_frame_cap(in, FrameCapPhase::PostInstallRender);
        CHECK_MSG(approx_eq(d.target_fps, 60.0), "auto, 0 and 60 mean 60 for a steps title");
        CHECK(!d.requested_unlimited);
        CHECK(!d.invalid_cap);
        CHECK(!d.fallback_to_60);
    }
    for (int cap : {30, 90, 120, 144, 240}) {
        in.fps_cap = cap;
        const FrameCapDecision d = resolve_frame_cap(in, FrameCapPhase::PostInstallRender);
        CHECK_MSG(approx_eq(d.target_fps, static_cast<double>(cap)), "30..240 with ready hooks must pass through");
        CHECK(!d.invalid_cap);
        CHECK(!d.fallback_to_60);
    }
    for (int cap : {29, 241, 360, 1000}) {
        in.fps_cap = cap;
        const FrameCapDecision d = resolve_frame_cap(in, FrameCapPhase::PostInstallRender);
        CHECK_MSG(approx_eq(d.target_fps, 60.0), "out-of-range caps fall back to 60");
        CHECK(d.invalid_cap);
        CHECK(!d.fallback_to_60);
    }
    in.high_rate_ready = false;
    for (int cap : {-1, 0, 60}) {
        in.fps_cap = cap;
        const FrameCapDecision d = resolve_frame_cap(in, FrameCapPhase::PostInstallRender);
        CHECK(approx_eq(d.target_fps, 60.0));
        CHECK(!d.fallback_to_60);
    }
    for (int cap : {30, 90, 120, 144, 240}) {
        in.fps_cap = cap;
        const FrameCapDecision d = resolve_frame_cap(in, FrameCapPhase::PostInstallRender);
        CHECK_MSG(approx_eq(d.target_fps, 60.0), "a non-60 cap without ready hooks falls back to 60");
        CHECK(d.fallback_to_60);
        CHECK(!d.invalid_cap);
        CHECK_MSG(!d.early_fallback, "after the hooks were evaluated a fallback is not early");
        const FrameCapDecision early = resolve_frame_cap(in, FrameCapPhase::Load);
        CHECK_MSG(early.fallback_to_60, "the fallback fact is the same before install_render");
        CHECK_MSG(early.early_fallback, "before install_render the fallback is marked early and its warning is held back");
        const FrameCapDecision start = resolve_frame_cap(in, FrameCapPhase::Start);
        CHECK(start.early_fallback);
    }
    in.fps_cap = 360;
    const FrameCapDecision invalid = resolve_frame_cap(in, FrameCapPhase::Load);
    CHECK(invalid.invalid_cap);
    CHECK(!invalid.fallback_to_60);
    CHECK(!invalid.early_fallback);
}

NXTEST(production_limiter_effective_fps_rule) {
    struct Case {
        double target;
        double game;
        double effective;
    };
    const Case cases[] = {{120.0, 60.0, 60.0},  {60.0, 120.0, 60.0},        {0.0, 120.0, 120.0},
                          {120.0, 0.0, 120.0},  {0.0, 0.0, 0.0},            {60.0 * 0.9995, 120.0, 60.0 * 0.9995},
                          {60.0, 60.0, 60.0},   {59.97, 0.0, 59.97}};
    for (const Case& c : cases) {
        nxrt::FrameLimiter lim;
        lim.set_target_fps(c.target);
        lim.set_game_fps(c.game);
        CHECK(approx_eq(lim.target_fps(), c.target));
        CHECK(approx_eq(lim.game_fps(), c.game));
        CHECK_MSG(approx_eq(lim.effective_fps(), c.effective), "FrameLimiter::effective_fps is the lower rate that is set");
    }
}

NXTEST(present_interval_matrix) {
    PresentIntervalInputs in;
    // [nvn] present_interval_hz = 0 turns the game rate off; an override does not change that.
    in.cfg_hz = 0.0;
    in.override_hz = 0.0;
    in.raw_interval = 1;
    PresentIntervalDecision d = resolve_present_interval(in);
    CHECK(!d.asked);
    CHECK(approx_eq(d.game_rate_fps, 0.0));
    CHECK_EQ(d.divisor, 1);
    in.override_hz = 120.0;
    d = resolve_present_interval(in);
    CHECK(!d.asked);
    CHECK(approx_eq(d.game_rate_fps, 0.0));
    CHECK(!d.override_used);
    CHECK_MSG(d.override_ignored, "an override while present_interval_hz is off must be reported as ignored");
    // A 30 Hz config with a 60 Hz display's present interval 1 gives 30; interval 0 and negative act as 1.
    in.cfg_hz = 30.0;
    in.override_hz = 0.0;
    in.raw_interval = 1;
    d = resolve_present_interval(in);
    CHECK(d.asked);
    CHECK(approx_eq(d.game_rate_fps, 30.0));
    CHECK(!d.override_used);
    CHECK(!d.interval_nonpositive);
    in.raw_interval = 2;
    d = resolve_present_interval(in);
    CHECK_EQ(d.divisor, 2);
    CHECK_MSG(approx_eq(d.game_rate_fps, 15.0), "present_interval 2 halves the game rate");
    in.raw_interval = 0;
    d = resolve_present_interval(in);
    CHECK(d.interval_nonpositive);
    CHECK_EQ(d.divisor, 1);
    CHECK(approx_eq(d.game_rate_fps, 30.0));
    in.raw_interval = -3;
    d = resolve_present_interval(in);
    CHECK(d.interval_nonpositive);
    CHECK_EQ(d.divisor, 1);
    CHECK(approx_eq(d.game_rate_fps, 30.0));
    // Overrides 60 and 120 with interval 1 and 2.
    in.raw_interval = 1;
    in.override_hz = 120.0;
    d = resolve_present_interval(in);
    CHECK(d.override_used);
    CHECK(approx_eq(d.effective_hz, 120.0));
    CHECK(approx_eq(d.game_rate_fps, 120.0));
    in.raw_interval = 2;
    d = resolve_present_interval(in);
    CHECK_EQ(d.divisor, 2);
    CHECK_MSG(approx_eq(d.game_rate_fps, 60.0), "an override of 120 with present_interval 2 gives 60");
    in.override_hz = 60.0;
    in.raw_interval = 1;
    d = resolve_present_interval(in);
    CHECK(d.override_used);
    CHECK(approx_eq(d.game_rate_fps, 60.0));
}

NXTEST(fresh_present_fps_is_a_measurement_rate) {
    CHECK(approx_eq(fresh_present_fps(0, 0), 0.0));
    CHECK(approx_eq(fresh_present_fps(1, 1000000000ull), 0.0));
    CHECK(approx_eq(fresh_present_fps(24, 0), 0.0));
    CHECK(approx_eq(fresh_present_fps(2, 1000000000ull), 1.0));
    CHECK(approx_eq(fresh_present_fps(61, 1000000000ull), 60.0));
}

NXTEST(movie_signals_use_factual_names_and_mask_config_text) {
    MovieSignals m;
    m.is_movie_playing = true;
    m.film_active = false;
    m.decoders_created = 1;
    m.decoders_destroyed = 1;
    CHECK_EQ(movie_live_decoders(m), 0ull);
    m.decoder_mode = "/home/someone/private mode text";
    m.decoder_mode_source = "ini";
    m.movies = "control\ntext";
    m.movies_source = "ini";
    const std::string s = format_movie_signals(m);
    std::printf("    movie: %s\n", s.c_str());
    CHECK(s.find("is_movie_playing=1 film_active=0") != std::string::npos);
    CHECK(s.find("video_decoders_live=0 video_decoders_created=1 video_decoders_destroyed=1") != std::string::npos);
    CHECK(s.find("video_decoder=unknown[ini]") != std::string::npos);
    CHECK(s.find("movies=unknown[ini]") != std::string::npos);
    CHECK(s.find("/home/someone") == std::string::npos);
    CHECK(s.find("private mode") == std::string::npos);
    CHECK(s.find("control") == std::string::npos);
    CHECK(s.find("sticky") == std::string::npos);
    CHECK(s.find("signal=") == std::string::npos);
    CHECK(s.find("cutscene=unknown") != std::string::npos);
    // An HLE decoder flag with no nn::codec film is reported as that pair, without a playback claim.
    m.is_movie_playing = true;
    m.film_active = false;
    m.decoders_created = 0;
    m.decoders_destroyed = 0;
    m.decoder_mode = "hle";
    m.movies = "skip";
    const std::string hle = format_movie_signals(m);
    CHECK(hle.find("is_movie_playing=1 film_active=0") != std::string::npos);
    CHECK(hle.find("video_decoder=hle[ini]") != std::string::npos);
    CHECK(hle.find("movies=skip[ini]") != std::string::npos);
    // Recognized mode values pass through; another value becomes unknown.
    for (const char* mode : {"library", "guest", "hle", "host", "off"}) {
        m.decoder_mode = mode;
        CHECK(format_movie_signals(m).find(std::string("video_decoder=") + mode + "[ini]") != std::string::npos);
    }
    m.decoder_mode = "host path";
    CHECK(format_movie_signals(m).find("video_decoder=unknown[ini]") != std::string::npos);
    m.movies = "host";
    CHECK(format_movie_signals(m).find("movies=host[ini]") != std::string::npos);
    m.movies = "other";
    CHECK(format_movie_signals(m).find("movies=unknown[ini]") != std::string::npos);
}

NXTEST(log_formats_expose_target_effective_and_sources) {
    const std::string lim = format_limiter_diagnostics({60.0, 120.0, 60.0});
    std::printf("    limiter: %s\n", lim.c_str());
    CHECK(lim.find("target 60.00 fps") != std::string::npos);
    CHECK(lim.find("game rate 120.00 fps") != std::string::npos);
    CHECK(lim.find("effective 60.00 fps") != std::string::npos);
    const std::string game_limited = format_limiter_diagnostics({0.0, 120.0, 120.0});
    CHECK(game_limited.find("target unlimited") != std::string::npos);
    CHECK(game_limited.find("game rate 120.00 fps") != std::string::npos);
    CHECK(game_limited.find("effective 120.00 fps") != std::string::npos);
    const std::string unlimited = format_limiter_diagnostics({0.0, 0.0, 0.0});
    CHECK(unlimited.find("target unlimited") != std::string::npos);
    CHECK(unlimited.find("game rate none") != std::string::npos);
    CHECK(unlimited.find("effective unlimited") != std::string::npos);
    CHECK_EQ(format_limiter_hud_value(0.0), std::string("Unlimited"));
    CHECK_EQ(format_limiter_hud_value(59.97, 1), std::string("60.0 FPS"));
    CHECK_EQ(format_limiter_hud_value(59.97, 2), std::string("59.97 FPS"));

    FrameCapReport r;
    r.stage = "live-settings";
    r.title = "xc2ns2";
    r.window = true;
    r.present_mode_known = true;
    r.present_mode = "fifo";
    r.cap = cap_input(120, true, true, 60.0);
    r.decision = resolve_frame_cap(r.cap, FrameCapPhase::Live);
    r.resolved_target = r.decision.target_fps;
    r.limiter_target = r.resolved_target;
    r.limiter_game = 120.0;
    r.limiter_effective = 59.97;
    r.xc2_config = true;
    r.xc2_fps = 120;
    r.xc2_fps_source = "env";
    r.fps_interval = 2;
    r.fps_interval_source = "default";
    r.fps_follow = true;
    r.fps_follow_source = "default";
    r.cutscene_fps = 60;
    r.cutscene_fps_source = "default";
    r.present_interval_hz = 30.0;
    r.present_interval_hz_source = "ini";
    r.vsync_cap_source = "default";
    r.movie.is_movie_playing = true;
    r.movie.film_active = false;
    r.movie.decoder_mode = "library";
    r.movie.decoder_mode_source = "ini";
    r.movie.movies = "host";
    r.movie.movies_source = "default";
    const std::string line = format_frame_cap_log(r);
    std::printf("    frame cap: %s\n", line.c_str());
    CHECK(line.find("stage=live-settings") != std::string::npos);
    CHECK(line.find("mode=display") != std::string::npos);
    CHECK(line.find("refresh=60.00") != std::string::npos);
    CHECK(line.find("present=fifo") != std::string::npos);
    CHECK(line.find("vsync=1 vsync_cap=1[default]") != std::string::npos);
    CHECK(line.find("fps_limit=120") != std::string::npos);
    CHECK(line.find("xc2=1") != std::string::npos);
    CHECK(line.find("xc2_fps=120[env]") != std::string::npos);
    CHECK(line.find("fps_interval=2[default]") != std::string::npos);
    CHECK(line.find("fps_follow=1[default]") != std::string::npos);
    CHECK(line.find("cutscene_fps=60[default]") != std::string::npos);
    CHECK(line.find("present_interval_hz=30.00[ini]") != std::string::npos);
    CHECK(line.find("vsync_cap_applied=1") != std::string::npos);
    CHECK(line.find("resolved=59.97") != std::string::npos);
    CHECK(line.find("limiter_effective=59.97") != std::string::npos);
    CHECK(line.find("movie={is_movie_playing=1 film_active=0") != std::string::npos);
    CHECK(line.find("video_decoder=library[ini]") != std::string::npos);
    CHECK(line.find("movies=host[default]") != std::string::npos);
}

NXTEST(steps_explicit_zero_logs_60_not_unlimited) {
    FrameCapReport r;
    r.stage = "post-install-render";
    r.title = "xc3ns2";
    r.window = true;
    r.present_mode_known = true;
    r.present_mode = "fifo";
    r.cap = FrameCapInputs{};
    r.cap.fps_cap = 0;
    r.cap.vsync = true;
    r.cap.vsync_cap = true;
    r.cap.display_refresh_hz = 60.0;
    r.cap.steps_at_frame_limit = true;
    r.cap.high_rate_ready = true;
    r.decision = resolve_frame_cap(r.cap, FrameCapPhase::PostInstallRender);
    CHECK(!r.decision.requested_unlimited);
    r.resolved_target = r.decision.target_fps;
    r.limiter_target = r.decision.target_fps;
    r.limiter_game = 0.0;
    r.limiter_effective = r.decision.target_fps;
    r.vsync_cap_source = "default";
    r.present_interval_hz_source = "default";
    const std::string line = format_frame_cap_log(r);
    std::printf("    steps zero cap: %s\n", line.c_str());
    CHECK(line.find("mode=steps") != std::string::npos);
    CHECK(line.find("fps_limit=0->60") != std::string::npos);
    CHECK(line.find("cap_unlimited=0") != std::string::npos);
    CHECK(line.find("resolved=60.00 limiter_target=60.00 limiter_game=0.00 limiter_effective=60.00") != std::string::npos);
    CHECK(line.find("fps_limit=unlimited") == std::string::npos);
    CHECK(line.find("cap_unlimited=1") == std::string::npos);

    // A display-rate title keeps explicit 0 as unlimited.
    r.cap.steps_at_frame_limit = false;
    r.cap.vsync = false;
    r.decision = resolve_frame_cap(r.cap, FrameCapPhase::PostInstallRender);
    CHECK(r.decision.requested_unlimited);
    r.resolved_target = r.decision.target_fps;
    r.limiter_target = 0.0;
    r.limiter_effective = 0.0;
    const std::string display = format_frame_cap_log(r);
    CHECK(display.find("mode=display") != std::string::npos);
    CHECK(display.find("fps_limit=unlimited") != std::string::npos);
    CHECK(display.find("cap_unlimited=1") != std::string::npos);
}

NXTEST(frame_rate_sample_exposes_independent_limiter_and_measured_cadence) {
    nxrt::FrameLimiter lim;
    lim.set_target_fps(120.0);
    lim.set_game_fps(60.0);
    FrameRateSample s;
    s.trigger = FrameRateSampleTrigger::Startup;
    s.limiter_target = lim.target_fps();
    s.limiter_game = lim.game_fps();
    s.limiter_effective = lim.effective_fps();
    s.present_mode_actual = "mailbox";
    s.present_mode_requested = "fifo";
    s.fresh_presents = 24;
    s.elapsed_ns = 766666667ull; // 23 intervals at 30 fps
    s.interval.title_default_hz = 0.0;
    s.interval.cfg_hz = 30.0;
    s.interval.cfg_source = "ini";
    s.interval.override_hz = 120.0;
    s.interval.raw_interval = 2;
    s.interval.decision = resolve_present_interval({30.0, 120.0, 2});
    s.movie_is_movie_playing = true;
    s.movie_film_active = false;
    const std::string line = format_frame_rate_sample(s);
    std::printf("    frame rate sample: %s\n", line.c_str());
    CHECK(approx_eq(lim.target_fps(), 120.0));
    CHECK(approx_eq(lim.game_fps(), 60.0));
    CHECK(approx_eq(lim.effective_fps(), 60.0));
    CHECK_MSG(approx_eq(fresh_present_fps(s.fresh_presents, s.elapsed_ns), 30.0, 1e-3),
              "the measured fresh-present cadence stands apart from signal-derived limiter rates");
    CHECK(line.find("trigger=startup") != std::string::npos);
    CHECK(line.find("limiter_target=120.00 limiter_game=60.00 limiter_effective=60.00") != std::string::npos);
    CHECK(line.find("present_mode_actual=mailbox present_mode_requested=fifo") != std::string::npos);
    CHECK(line.find("fresh_presents=24 fresh_elapsed_ms=766.7 fresh_fps=30.00") != std::string::npos);
    CHECK(line.find("present_interval_cfg_hz=30.00[ini] title_default=0.00 override_hz=120.00 raw_interval=2 divisor=2") !=
          std::string::npos);
    CHECK(line.find("interval_nonpositive=0 effective_hz=120.00 asked=1 override_used=1 override_ignored=0 game_rate=60.00") !=
          std::string::npos);
    CHECK(line.find("movie_is_movie_playing=1 movie_film_active=0") != std::string::npos);
    CHECK(line.find("fresh_note=fresh_non_again_guest_present_cadence_over_wall_time_not_display_logic_or_framegen_rate") != std::string::npos);
}

NXTEST(frame_rate_sample_reports_inactive_interval_and_change_trigger) {
    FrameRateSample s;
    s.trigger = FrameRateSampleTrigger::Change;
    s.limiter_target = 0.0;
    s.limiter_game = 0.0;
    s.limiter_effective = 0.0;
    s.present_mode_actual = "immediate";
    s.present_mode_requested = "immediate";
    s.fresh_presents = 24;
    s.elapsed_ns = 400000000ull;
    s.interval.title_default_hz = 0.0;
    s.interval.cfg_hz = 0.0;
    s.interval.cfg_source = "default";
    s.interval.override_hz = 120.0;
    s.interval.raw_interval = 0;
    s.interval.decision = resolve_present_interval({0.0, 120.0, 0});
    s.movie_is_movie_playing = false;
    s.movie_film_active = false;
    const std::string line = format_frame_rate_sample(s);
    std::printf("    inactive interval sample: %s\n", line.c_str());
    CHECK(line.find("trigger=change") != std::string::npos);
    CHECK(line.find("limiter_target=0.00 limiter_game=0.00 limiter_effective=0.00") != std::string::npos);
    CHECK(line.find("fresh_presents=24 fresh_elapsed_ms=400.0 fresh_fps=57.50") != std::string::npos);
    CHECK(line.find("present_interval_cfg_hz=0.00[default] title_default=0.00 override_hz=120.00 raw_interval=0 divisor=1") !=
          std::string::npos);
    CHECK(line.find("interval_nonpositive=1 effective_hz=0.00 asked=0 override_used=0 override_ignored=1 game_rate=0.00") !=
          std::string::npos);
    CHECK(line.find("movie_is_movie_playing=0 movie_film_active=0") != std::string::npos);
}

NXTEST(frame_rate_sampler_counts_only_fresh_successful_submissions) {
    const uint64_t step = 16666667ull;
    const uint64_t t0 = 1000000000ull;
    FrameRateSamplerState state;
    FrameRateSamplerInputs in = sampler_input(t0);

    // A repeat or a failed queue submission before any accepted call leaves the sampler unset.
    in.again = true;
    CHECK(!frame_rate_sampler_observe(state, in).emit);
    CHECK(!state.have_state);
    CHECK_EQ(state.fresh_presents, 0u);
    in.again = false;
    in.submitted = false;
    CHECK(!frame_rate_sampler_observe(state, in).emit);
    CHECK(!state.have_state);
    CHECK_EQ(state.fresh_presents, 0u);

    in.submitted = true;
    CHECK(!frame_rate_sampler_observe(state, in).emit);
    CHECK(state.have_state);
    CHECK(state.collecting);
    CHECK(state.trigger == FrameRateSampleTrigger::Startup);
    CHECK_EQ(state.fresh_presents, 1u);

    for (uint32_t i = 2; i < kFrameRateSamplePresents; ++i) {
        FrameRateSamplerInputs ignored = in;
        ignored.end_ns = t0 + (i - 1) * step - 1;
        ignored.again = true;
        CHECK(!frame_rate_sampler_observe(state, ignored).emit);
        ignored.again = false;
        ignored.submitted = false;
        CHECK(!frame_rate_sampler_observe(state, ignored).emit);
        CHECK_EQ(state.fresh_presents, i - 1);
        in.end_ns = t0 + (i - 1) * step;
        CHECK(!frame_rate_sampler_observe(state, in).emit);
        CHECK_EQ(state.fresh_presents, i);
    }
    in.end_ns = t0 + (kFrameRateSamplePresents - 1) * step;
    const FrameRateSampleDecision d = frame_rate_sampler_observe(state, in);
    CHECK(d.emit);
    CHECK(d.trigger == FrameRateSampleTrigger::Startup);
    CHECK_EQ(d.fresh_presents, kFrameRateSamplePresents);
    CHECK_EQ(d.elapsed_ns, (kFrameRateSamplePresents - 1) * step);
    CHECK(!state.collecting);
    CHECK_EQ(state.followup_index, 0);
    CHECK_EQ(state.followup_base_ns, in.end_ns);

    // After the sample, a repeat or failed submit does not start the 30 s follow-up.
    FrameRateSamplerInputs ignored = in;
    ignored.end_ns = state.followup_base_ns + kFrameRateFollowupDelaysNs[0];
    ignored.again = true;
    CHECK(!frame_rate_sampler_observe(state, ignored).emit);
    ignored.again = false;
    ignored.submitted = false;
    CHECK(!frame_rate_sampler_observe(state, ignored).emit);
    CHECK(!state.collecting);
    CHECK_EQ(state.followup_index, 0);
    CHECK_EQ(state.fresh_presents, kFrameRateSamplePresents);
}

NXTEST(frame_rate_sampler_followups_stay_bounded_and_change_resets) {
    const uint64_t step = 10000000ull;
    const uint64_t t0 = 2000000000ull;
    FrameRateSamplerInputs in = sampler_input(t0);
    FrameRateSamplerState state;
    FrameRateSampleDecision d = feed_fresh_submissions(state, in, t0, step);
    CHECK(d.trigger == FrameRateSampleTrigger::Startup);
    CHECK_EQ(d.fresh_presents, kFrameRateSamplePresents);
    CHECK_EQ(d.elapsed_ns, (kFrameRateSamplePresents - 1) * step);
    const uint64_t base_ns = t0 + (kFrameRateSamplePresents - 1) * step;
    CHECK_EQ(state.followup_base_ns, base_ns);

    CHECK_EQ(std::string(frame_rate_sample_trigger_name(FrameRateSampleTrigger::Startup)), std::string("startup"));
    CHECK_EQ(std::string(frame_rate_sample_trigger_name(FrameRateSampleTrigger::Change)), std::string("change"));
    CHECK_EQ(std::string(frame_rate_sample_trigger_name(FrameRateSampleTrigger::Followup30s)), std::string("followup_30s"));
    CHECK_EQ(std::string(frame_rate_sample_trigger_name(FrameRateSampleTrigger::Followup90s)), std::string("followup_90s"));
    CHECK_EQ(std::string(frame_rate_sample_trigger_name(FrameRateSampleTrigger::Followup180s)), std::string("followup_180s"));
    FrameRateSample formatted;
    formatted.trigger = FrameRateSampleTrigger::Followup90s;
    CHECK(format_frame_rate_sample(formatted).find("trigger=followup_90s") != std::string::npos);

    // No follow-up before 30 s; at 30 s a new 24-submission measurement starts, excluding the gap from startup.
    FrameRateSamplerInputs before = in;
    before.end_ns = base_ns + kFrameRateFollowupDelaysNs[0] - 1;
    CHECK(!frame_rate_sampler_observe(state, before).emit);
    CHECK(!state.collecting);
    CHECK_EQ(state.followup_index, 0);

    const uint64_t f30 = base_ns + kFrameRateFollowupDelaysNs[0];
    d = feed_fresh_submissions(state, in, f30, step);
    CHECK(d.trigger == FrameRateSampleTrigger::Followup30s);
    CHECK_EQ(d.elapsed_ns, (kFrameRateSamplePresents - 1) * step);
    CHECK_EQ(state.followup_index, 1);
    CHECK(!state.collecting);

    // Repeats and failed submits at the 90 s time do not start the next follow-up.
    FrameRateSamplerInputs ignored = in;
    ignored.end_ns = base_ns + kFrameRateFollowupDelaysNs[1];
    ignored.again = true;
    CHECK(!frame_rate_sampler_observe(state, ignored).emit);
    ignored.again = false;
    ignored.submitted = false;
    CHECK(!frame_rate_sampler_observe(state, ignored).emit);
    CHECK(!state.collecting);
    CHECK_EQ(state.followup_index, 1);

    const uint64_t f90 = base_ns + kFrameRateFollowupDelaysNs[1];
    d = feed_fresh_submissions(state, in, f90, step);
    CHECK(d.trigger == FrameRateSampleTrigger::Followup90s);
    CHECK_EQ(d.elapsed_ns, (kFrameRateSamplePresents - 1) * step);
    CHECK_EQ(state.followup_index, 2);

    const uint64_t f180 = base_ns + kFrameRateFollowupDelaysNs[2];
    d = feed_fresh_submissions(state, in, f180, step);
    CHECK(d.trigger == FrameRateSampleTrigger::Followup180s);
    CHECK_EQ(d.elapsed_ns, (kFrameRateSamplePresents - 1) * step);
    CHECK_EQ(state.followup_index, kFrameRateFollowupCount);
    CHECK(!state.collecting);

    // Steady state: later fresh submissions emit nothing and collect nothing.
    uint32_t extra_emits = 0;
    for (uint32_t i = 0; i < 1000; ++i) {
        FrameRateSamplerInputs later = in;
        later.end_ns = f180 + static_cast<uint64_t>(i + 1) * 1000000000ull;
        extra_emits += frame_rate_sampler_observe(state, later).emit ? 1u : 0u;
        CHECK(!state.collecting);
    }
    CHECK_EQ(extra_emits, 0u);
    CHECK_EQ(state.followup_index, kFrameRateFollowupCount);

    // Without follow-ups (other titles), the startup sample is the only one.
    FrameRateSamplerState plain;
    FrameRateSamplerInputs plain_in = sampler_input(t0, false);
    d = feed_fresh_submissions(plain, plain_in, t0, step);
    CHECK(d.trigger == FrameRateSampleTrigger::Startup);
    uint32_t plain_emits = 0;
    for (uint64_t t = t0 + kFrameRateFollowupDelaysNs[0]; t <= t0 + 200000000000ull; t += 1000000000ull) {
        FrameRateSamplerInputs later = plain_in;
        later.end_ns = t;
        plain_emits += frame_rate_sampler_observe(plain, later).emit ? 1u : 0u;
    }
    CHECK_EQ(plain_emits, 0u);

    // A change during the first follow-up cancels it and collects a 24-submission change sample instead.
    FrameRateSamplerState changing;
    FrameRateSamplerInputs change_in = sampler_input(t0);
    d = feed_fresh_submissions(changing, change_in, t0, step);
    CHECK(d.trigger == FrameRateSampleTrigger::Startup);
    const uint64_t change_base = t0 + (kFrameRateSamplePresents - 1) * step;
    const uint64_t follow_start = change_base + kFrameRateFollowupDelaysNs[0];
    for (uint32_t i = 0; i < 5; ++i) {
        FrameRateSamplerInputs partial = change_in;
        partial.end_ns = follow_start + i * step;
        CHECK(!frame_rate_sampler_observe(changing, partial).emit);
    }
    CHECK(changing.collecting);
    CHECK(changing.trigger == FrameRateSampleTrigger::Followup30s);
    CHECK_EQ(changing.fresh_presents, 5u);

    FrameRateSamplerInputs changed = change_in;
    changed.limiter_target = 90.0;
    changed.end_ns = follow_start + 5 * step;
    CHECK(!frame_rate_sampler_observe(changing, changed).emit);
    CHECK(changing.collecting);
    CHECK(changing.trigger == FrameRateSampleTrigger::Change);
    CHECK_EQ(changing.fresh_presents, 1u);
    CHECK_EQ(changing.followup_index, 0);
    for (uint32_t i = 1; i < kFrameRateSamplePresents - 1; ++i) {
        changed.end_ns = follow_start + (5 + i) * step;
        CHECK(!frame_rate_sampler_observe(changing, changed).emit);
    }
    changed.end_ns = follow_start + (5 + kFrameRateSamplePresents - 1) * step;
    d = frame_rate_sampler_observe(changing, changed);
    CHECK(d.emit);
    CHECK(d.trigger == FrameRateSampleTrigger::Change);
    CHECK_EQ(d.fresh_presents, kFrameRateSamplePresents);
    CHECK_EQ(d.elapsed_ns, (kFrameRateSamplePresents - 1) * step);
    CHECK_EQ(changing.followup_base_ns, changed.end_ns);
}
