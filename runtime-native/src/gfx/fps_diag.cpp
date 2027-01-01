// SPDX-License-Identifier: GPL-3.0-or-later
#include "fps_diag.h"

#include <cstdarg>
#include <cstdio>
#include <vector>

namespace nxrt::gfx {
namespace {

void appendf(std::string& out, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char small[256];
    const int need = std::vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (need < 0) return;
    if (static_cast<std::size_t>(need) < sizeof small) {
        out.append(small, static_cast<std::size_t>(need));
        return;
    }
    std::vector<char> big(static_cast<std::size_t>(need) + 1);
    va_list ap2;
    va_start(ap2, fmt);
    std::vsnprintf(big.data(), big.size(), fmt, ap2);
    va_end(ap2);
    out.append(big.data(), static_cast<std::size_t>(need));
}

std::string fps_cap_name(int fps_cap, bool steps_at_frame_limit) {
    if (fps_cap < 0) return "auto";
    if (fps_cap == 0) return steps_at_frame_limit ? "0->60" : "unlimited";
    return std::to_string(fps_cap);
}

const char* recognized_decoder_mode(const std::string& mode) {
    if (mode == "library") return "library";
    if (mode == "guest") return "guest";
    if (mode == "hle") return "hle";
    if (mode == "host") return "host";
    if (mode == "off") return "off";
    return "unknown";
}

const char* recognized_movies(const std::string& movies) {
    if (movies == "host") return "host";
    if (movies == "skip") return "skip";
    return "unknown";
}

void append_present_interval_fields(std::string& s, const PresentIntervalReport& r) {
    const PresentIntervalDecision& d = r.decision;
    appendf(s, " present_interval_cfg_hz=%.2f[%s] title_default=%.2f override_hz=%.2f raw_interval=%d divisor=%d interval_nonpositive=%d effective_hz=%.2f asked=%d override_used=%d override_ignored=%d game_rate=%.2f",
            r.cfg_hz, r.cfg_source.empty() ? "?" : r.cfg_source.c_str(), r.title_default_hz, r.override_hz, r.raw_interval,
            d.divisor, d.interval_nonpositive ? 1 : 0, d.effective_hz, d.asked ? 1 : 0, d.override_used ? 1 : 0,
            d.override_ignored ? 1 : 0, d.game_rate_fps);
}

} // namespace

FrameCapDecision resolve_frame_cap(const FrameCapInputs& in, FrameCapPhase phase) {
    FrameCapDecision d;
    d.refresh_known = in.display_refresh_hz > 0.0;
    d.requested_auto = in.fps_cap < 0;
    d.requested_unlimited = in.fps_cap == 0 && !in.steps_at_frame_limit;

    if (in.steps_at_frame_limit) {
        const int requested = in.fps_cap;
        d.invalid_cap = requested != -1 && requested != 0 && (requested < 30 || requested > 240);
        const bool explicit_other = requested != -1 && requested != 0 && requested != 60;
        d.fallback_to_60 = !d.invalid_cap && explicit_other && !in.high_rate_ready;
        d.early_fallback = d.fallback_to_60 && (phase == FrameCapPhase::Load || phase == FrameCapPhase::Start);
        d.target_fps = requested >= 30 && requested <= 240 && (requested == 60 || in.high_rate_ready)
                           ? static_cast<double>(requested)
                           : 60.0;
        return d;
    }

    double cap = static_cast<double>(in.fps_cap);
    if (cap < 0.0) {
        d.auto_without_refresh = !d.refresh_known;
        cap = d.refresh_known ? in.display_refresh_hz : 0.0;
    }
    if (in.vsync && in.fps_cap == 0) {
        cap = 0.0;
    } else if (in.vsync) {
        if (cap <= 0.0 || (in.display_refresh_hz > 0.0 && cap >= in.display_refresh_hz)) {
            if (in.vsync_cap && in.display_refresh_hz > 0.0) {
                cap = in.display_refresh_hz * 0.9995;
                d.vsync_cap_applied = true;
                d.is_vsync_limit = true;
            } else {
                cap = 0.0;
            }
        }
    }
    d.target_fps = cap;
    return d;
}

PresentIntervalDecision resolve_present_interval(const PresentIntervalInputs& in) {
    PresentIntervalDecision d;
    d.asked = in.cfg_hz > 0.0;
    d.interval_nonpositive = in.raw_interval <= 0;
    d.divisor = d.interval_nonpositive ? 1 : in.raw_interval;
    d.override_ignored = in.override_hz > 0.0 && !d.asked;
    d.override_used = in.override_hz > 0.0 && d.asked;
    if (d.asked) {
        d.effective_hz = d.override_used ? in.override_hz : in.cfg_hz;
        d.game_rate_fps = d.effective_hz / static_cast<double>(d.divisor);
    }
    return d;
}

uint64_t movie_live_decoders(const MovieSignals& m) {
    return m.decoders_created >= m.decoders_destroyed ? m.decoders_created - m.decoders_destroyed : 0;
}

std::string format_movie_signals(const MovieSignals& m) {
    std::string s;
    appendf(s, "is_movie_playing=%d film_active=%d video_decoders_live=%llu video_decoders_created=%llu video_decoders_destroyed=%llu video_decoder=%s[%s] video_codec_enabled=%d movie_decoder_enabled=%d title_movie_decoder=%d movies_skip=%d",
            m.is_movie_playing ? 1 : 0, m.film_active ? 1 : 0, static_cast<unsigned long long>(movie_live_decoders(m)),
            static_cast<unsigned long long>(m.decoders_created), static_cast<unsigned long long>(m.decoders_destroyed),
            recognized_decoder_mode(m.decoder_mode), m.decoder_mode_source.empty() ? "?" : m.decoder_mode_source.c_str(),
            m.video_codec_enabled ? 1 : 0, m.movie_decoder_enabled ? 1 : 0, m.title_movie_decoder ? 1 : 0, m.movies_skip ? 1 : 0);
    appendf(s, " movies=%s[%s] cutscene=%s frames_decoded=%llu frames_delivered=%llu frames_read=%llu decode_errors=%llu",
            recognized_movies(m.movies), m.movies_source.empty() ? "?" : m.movies_source.c_str(),
            m.cutscene_known ? (m.cutscene ? "1" : "0") : "unknown", static_cast<unsigned long long>(m.frames_decoded),
            static_cast<unsigned long long>(m.frames_delivered), static_cast<unsigned long long>(m.frames_read),
            static_cast<unsigned long long>(m.decode_errors));
    return s;
}

std::string format_frame_cap_log(const FrameCapReport& r) {
    const FrameCapInputs& cap = r.cap;
    const FrameCapDecision& d = r.decision;
    std::string s;
    appendf(s, "frame cap diag: stage=%s title=%s mode=%s window=%d refresh=%.2f present=%s vsync=%d vsync_cap=%d[%s] fps_limit=%s xc2=%d",
            r.stage.empty() ? "?" : r.stage.c_str(), r.title.empty() ? "?" : r.title.c_str(),
            cap.steps_at_frame_limit ? "steps" : "display", r.window ? 1 : 0, cap.display_refresh_hz,
            r.present_mode_known && !r.present_mode.empty() ? r.present_mode.c_str() : "unknown", cap.vsync ? 1 : 0,
            cap.vsync_cap ? 1 : 0, r.vsync_cap_source.empty() ? "?" : r.vsync_cap_source.c_str(),
            fps_cap_name(cap.fps_cap, cap.steps_at_frame_limit).c_str(), r.xc2_config ? 1 : 0);
    if (r.xc2_config) {
        appendf(s, " xc2_fps=%lld[%s] fps_interval=%lld[%s] fps_follow=%d[%s] cutscene_fps=%lld[%s] present_interval_hz=%.2f[%s] override_hz=%.2f",
                static_cast<long long>(r.xc2_fps), r.xc2_fps_source.empty() ? "?" : r.xc2_fps_source.c_str(),
                static_cast<long long>(r.fps_interval), r.fps_interval_source.empty() ? "?" : r.fps_interval_source.c_str(),
                r.fps_follow ? 1 : 0, r.fps_follow_source.empty() ? "?" : r.fps_follow_source.c_str(),
                static_cast<long long>(r.cutscene_fps), r.cutscene_fps_source.empty() ? "?" : r.cutscene_fps_source.c_str(),
                r.present_interval_hz, r.present_interval_hz_source.empty() ? "?" : r.present_interval_hz_source.c_str(),
                r.present_interval_override);
    } else {
        appendf(s, " xc2=n/a present_interval_hz=%.2f[%s] override_hz=%.2f", r.present_interval_hz,
                r.present_interval_hz_source.empty() ? "?" : r.present_interval_hz_source.c_str(), r.present_interval_override);
    }
    appendf(s, " resolved=%.2f limiter_target=%.2f limiter_game=%.2f limiter_effective=%.2f cap_auto=%d cap_unlimited=%d refresh_known=%d auto_no_refresh=%d vsync_cap_applied=%d is_vsync_limit=%d invalid_cap=%d fallback_to_60=%d early_fallback=%d high_rate_hook=%d high_rate_ready=%d movie={%s}",
            r.resolved_target, r.limiter_target, r.limiter_game, r.limiter_effective, d.requested_auto ? 1 : 0,
            d.requested_unlimited ? 1 : 0, d.refresh_known ? 1 : 0, d.auto_without_refresh ? 1 : 0, d.vsync_cap_applied ? 1 : 0,
            d.is_vsync_limit ? 1 : 0, d.invalid_cap ? 1 : 0, d.fallback_to_60 ? 1 : 0, d.early_fallback ? 1 : 0,
            r.high_rate_hook ? 1 : 0, r.high_rate_ready ? 1 : 0, format_movie_signals(r.movie).c_str());
    return s;
}

double fresh_present_fps(uint32_t fresh_presents, uint64_t elapsed_ns) {
    if (fresh_presents < 2 || elapsed_ns == 0) return 0.0;
    return static_cast<double>(fresh_presents - 1) * 1e9 / static_cast<double>(elapsed_ns);
}

const char* frame_rate_sample_trigger_name(FrameRateSampleTrigger trigger) {
    switch (trigger) {
        case FrameRateSampleTrigger::Startup: return "startup";
        case FrameRateSampleTrigger::Change: return "change";
        case FrameRateSampleTrigger::Followup30s: return "followup_30s";
        case FrameRateSampleTrigger::Followup90s: return "followup_90s";
        case FrameRateSampleTrigger::Followup180s: return "followup_180s";
    }
    return "unknown";
}

FrameRateSampleDecision frame_rate_sampler_observe(FrameRateSamplerState& st, const FrameRateSamplerInputs& in) {
    FrameRateSampleDecision out;
    if (in.again || !in.submitted) return out;
    const bool changed = !st.have_state || in.limiter_target != st.target || in.limiter_game != st.game ||
                         in.limiter_effective != st.effective || in.present_mode_actual != st.actual_mode ||
                         in.present_mode_requested != st.requested_mode;
    if (changed) {
        st.have_state = true;
        st.target = in.limiter_target;
        st.game = in.limiter_game;
        st.effective = in.limiter_effective;
        st.actual_mode = in.present_mode_actual;
        st.requested_mode = in.present_mode_requested;
        st.trigger = st.started ? FrameRateSampleTrigger::Change : FrameRateSampleTrigger::Startup;
        st.started = true;
        st.collecting = true;
        st.first_end_ns = in.end_ns;
        st.fresh_presents = 1;
        st.followup_index = 0;
        st.followup_base_ns = 0;
        return out;
    }
    if (st.collecting) {
        ++st.fresh_presents;
        if (st.fresh_presents < kFrameRateSamplePresents) return out;
        st.collecting = false;
        if (st.trigger == FrameRateSampleTrigger::Startup || st.trigger == FrameRateSampleTrigger::Change)
            st.followup_base_ns = in.end_ns;
        out.emit = true;
        out.trigger = st.trigger;
        out.fresh_presents = st.fresh_presents;
        out.elapsed_ns = in.end_ns > st.first_end_ns ? in.end_ns - st.first_end_ns : 0;
        return out;
    }
    if (!in.followups || st.followup_index >= kFrameRateFollowupCount) return out;
    if (in.end_ns < st.followup_base_ns ||
        in.end_ns - st.followup_base_ns < kFrameRateFollowupDelaysNs[st.followup_index])
        return out;
    static constexpr FrameRateSampleTrigger kFollowups[kFrameRateFollowupCount] = {
        FrameRateSampleTrigger::Followup30s, FrameRateSampleTrigger::Followup90s, FrameRateSampleTrigger::Followup180s};
    st.collecting = true;
    st.first_end_ns = in.end_ns;
    st.fresh_presents = 1;
    st.trigger = kFollowups[st.followup_index];
    ++st.followup_index;
    return out;
}

std::string format_frame_rate_sample(const FrameRateSample& r) {
    std::string s;
    appendf(s, "frame rate sample: trigger=%s limiter_target=%.2f limiter_game=%.2f limiter_effective=%.2f present_mode_actual=%s present_mode_requested=%s fresh_presents=%u fresh_elapsed_ms=%.1f fresh_fps=%.2f",
            frame_rate_sample_trigger_name(r.trigger), r.limiter_target, r.limiter_game, r.limiter_effective,
            r.present_mode_actual.empty() ? "unknown" : r.present_mode_actual.c_str(),
            r.present_mode_requested.empty() ? "unknown" : r.present_mode_requested.c_str(), r.fresh_presents,
            static_cast<double>(r.elapsed_ns) * 1e-6, fresh_present_fps(r.fresh_presents, r.elapsed_ns));
    append_present_interval_fields(s, r.interval);
    appendf(s, " movie_is_movie_playing=%d movie_film_active=%d fresh_note=fresh_non_again_guest_present_cadence_over_wall_time_not_display_logic_or_framegen_rate",
            r.movie_is_movie_playing ? 1 : 0, r.movie_film_active ? 1 : 0);
    return s;
}

std::string format_limiter_diagnostics(const LimiterUi& s) {
    std::string out = "target ";
    if (s.target > 0.0) appendf(out, "%.2f fps", s.target);
    else out += "unlimited";
    out += ", game rate ";
    if (s.game > 0.0) appendf(out, "%.2f fps", s.game);
    else out += "none";
    out += ", effective ";
    if (s.effective > 0.0) appendf(out, "%.2f fps", s.effective);
    else out += "unlimited";
    return out;
}

std::string format_limiter_hud_value(double fps, int decimals) {
    if (!(fps > 0.0)) return "Unlimited";
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f FPS", decimals, fps);
    return buf;
}

} // namespace nxrt::gfx
