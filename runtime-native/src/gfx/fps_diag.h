// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-rate diagnostics for play mode and the NVN present path. Pure helpers: callers read the settings,
// configuration, display, limiter, renderer and movie values and pass them in. Nothing here reads a clock, writes a
// log or depends on the runtime. play.cpp and nvn_present.cpp call the production frame-cap, present-interval and
// bounded-sampler rules here, and the log and overlay text is formatted here so it can be tested without a window
// or a device.
#pragma once
#include <cstdint>
#include <string>

namespace nxrt::gfx {

// When apply_frame_cap is evaluated. Load and Start run before the game's install_render hook, so a non-60
// cap for a title with steps_at_frame_limit cannot know yet whether its high-rate hooks are active. Live
// and PostInstallRender run after the hooks were installed.
enum class FrameCapPhase : uint8_t { Load, Start, Live, PostInstallRender };

struct FrameCapInputs {
    int fps_cap = -1;                  // F1 [display] fps_limit: -1 auto, 0 unlimited (or 60 for a steps title), else a cap
    bool vsync = false;                // F1 vsync
    bool vsync_cap = true;             // [latency] vsync_cap
    double display_refresh_hz = 0;     // 0: no window or unknown refresh
    bool steps_at_frame_limit = false; // the title takes its logic step from the frame limit (Xenoblade 3)
    bool high_rate_ready = false;      // the title's high-rate hooks are installed and verified
};

struct FrameCapDecision {
    double target_fps = 0;             // limiter target after the resolution (0 = no limiter)
    bool refresh_known = false;
    bool requested_auto = false;       // fps_cap < 0
    bool requested_unlimited = false;  // fps_cap == 0 for a display-rate title (a steps title resolves 0 to 60)
    bool vsync_cap_applied = false;    // the vsync branch set the target to refresh * 0.9995
    bool is_vsync_limit = false;       // the target is that vsync cap
    bool auto_without_refresh = false; // fps_cap auto with no known refresh: no limit
    bool invalid_cap = false;          // steps_at_frame_limit: requested cap is outside 30..240
    bool fallback_to_60 = false;       // steps_at_frame_limit: valid non-60 cap without high_rate_ready
    bool early_fallback = false;       // fallback_to_60 before the hooks were evaluated (Load or Start)
};

FrameCapDecision resolve_frame_cap(const FrameCapInputs& in, FrameCapPhase phase);

struct PresentIntervalInputs {
    double cfg_hz = 0;      // [nvn] present_interval_hz (or the title's default)
    double override_hz = 0; // present_interval_hz_override()
    int raw_interval = 0;   // window.present_interval as the guest left it
};

struct PresentIntervalDecision {
    bool asked = false;             // cfg_hz > 0
    bool override_used = false;     // asked and override_hz > 0
    bool override_ignored = false;  // override_hz > 0 while cfg_hz <= 0
    int divisor = 1;                // interval <= 0 is treated as 1
    bool interval_nonpositive = false;
    double effective_hz = 0;        // the hz game_rate divides (0 when not asked)
    double game_rate_fps = 0;       // effective_hz / divisor, or 0 when not asked
};

PresentIntervalDecision resolve_present_interval(const PresentIntervalInputs& in);

// Host movie-layer signals, not playback proof. is_movie_playing is media::is_movie_playing(): the host
// movie::Decoder CPU-frame registry is non-empty. In a build with DAV1D it stays true after the first decoder is
// created because movie_vdec.cpp never removes a decoder from that registry (without DAV1D it is always false).
// An HLE movie::Decoder ([media] video_decoder = hle or host) registers there too, without a host nn::codec film.
// film_active is media::media_film_active(), the host nn::codec film flag. The decoder and frame counters come from
// media::video_codec_stats(); their live difference is clamped at zero and can stay positive when an abandoned decoder
// was never finalized. video_decoder and movies are the configured [media] values; formatting prints a recognized
// value or the fixed word unknown. cutscene is reserved for a Xenoblade 2 real-time cutscene flag read from guest
// memory; play mode does not read it and prints cutscene=unknown.
struct MovieSignals {
    bool is_movie_playing = false; // media::is_movie_playing()
    bool film_active = false;      // media::media_film_active()
    uint64_t decoders_created = 0;
    uint64_t decoders_destroyed = 0;
    uint64_t frames_decoded = 0;
    uint64_t frames_delivered = 0;
    uint64_t frames_read = 0;
    uint64_t decode_errors = 0;
    std::string decoder_mode; // [media] video_decoder
    std::string decoder_mode_source;
    bool video_codec_enabled = false;
    bool movie_decoder_enabled = false;
    bool title_movie_decoder = false; // game::Info::movie_video_decoder
    bool movies_skip = false;         // [media] movies = skip
    std::string movies;
    std::string movies_source;
    bool cutscene_known = false;
    bool cutscene = false;
};

uint64_t movie_live_decoders(const MovieSignals& m);
std::string format_movie_signals(const MovieSignals& m);

struct FrameCapReport {
    std::string stage; // load, start, live-settings, live-monitor, live-window-mode, post-install-render
    std::string title; // game::Info::id
    bool window = false;
    bool present_mode_known = false;
    std::string present_mode;
    FrameCapInputs cap;
    FrameCapDecision decision;
    double resolved_target = 0;
    double limiter_target = 0;
    double limiter_game = 0;
    double limiter_effective = 0;
    bool high_rate_hook = false;  // the title names a high_rate_ready check
    bool high_rate_ready = false; // the value it returned
    bool xc2_config = false;      // [xc2] keys apply to this title
    int64_t xc2_fps = 0;
    std::string xc2_fps_source;
    int64_t fps_interval = 0;
    std::string fps_interval_source;
    bool fps_follow = false;
    std::string fps_follow_source;
    int64_t cutscene_fps = 0;
    std::string cutscene_fps_source;
    double present_interval_hz = 0;
    std::string present_interval_hz_source;
    double present_interval_override = 0;
    std::string vsync_cap_source;
    MovieSignals movie;
};

std::string format_frame_cap_log(const FrameCapReport& r);

struct PresentIntervalReport {
    double title_default_hz = 0;
    double cfg_hz = 0;
    std::string cfg_source;
    double override_hz = 0;
    int raw_interval = 0;
    PresentIntervalDecision decision;
};

// A present call counts as a fresh sample submission only when it is not a repeat (again == false) and its
// queue submission succeeded. Renderer::end_frame sets SubmitPrefix::submitted from its vkQueueSubmit2
// result; that says the frame submission was accepted, not that vkQueuePresentKHR or the display succeeded.
enum class FrameRateSampleTrigger : uint8_t { Startup, Change, Followup30s, Followup90s, Followup180s };

const char* frame_rate_sample_trigger_name(FrameRateSampleTrigger trigger);

inline constexpr uint32_t kFrameRateSamplePresents = 24;
inline constexpr int kFrameRateFollowupCount = 3;
inline constexpr uint64_t kFrameRateFollowupDelaysNs[kFrameRateFollowupCount] = {
    30000000000ull, 90000000000ull, 180000000000ull};

struct FrameRateSamplerInputs {
    bool again = false;     // repeated presentation: not a fresh submission
    bool submitted = false; // the end_frame queue submission succeeded (SubmitPrefix::submitted)
    bool followups = false; // delayed follow-up samples (Xenoblade 2)
    uint64_t end_ns = 0;    // frame_end timestamp of this present call
    double limiter_target = 0;
    double limiter_game = 0;
    double limiter_effective = 0;
    int present_mode_actual = 0;
    int present_mode_requested = 0;
};

struct FrameRateSamplerState {
    bool have_state = false;
    bool started = false;
    bool collecting = false;
    FrameRateSampleTrigger trigger = FrameRateSampleTrigger::Startup;
    double target = 0;
    double game = 0;
    double effective = 0;
    int actual_mode = 0;
    int requested_mode = 0;
    uint64_t first_end_ns = 0;
    uint32_t fresh_presents = 0;
    int followup_index = 0;
    uint64_t followup_base_ns = 0;
};

struct FrameRateSampleDecision {
    bool emit = false;
    FrameRateSampleTrigger trigger = FrameRateSampleTrigger::Startup;
    uint32_t fresh_presents = 0;
    uint64_t elapsed_ns = 0;
};

// The pure sampler state machine. It ignores repeats and failed submissions, emits one sample at startup and
// one per limiter or present-mode change after 24 counted submissions, and with followups enabled (Xenoblade 2)
// emits at most three more 24-submission samples, at 30, 90 and 180 s after the last startup or change sample.
// Each sample measures the interval between its own first and last counted submission, so a gap before a
// follow-up starts does not enter its cadence.
FrameRateSampleDecision frame_rate_sampler_observe(FrameRateSamplerState& state, const FrameRateSamplerInputs& in);

// One bounded sample of successful fresh present-call submissions after startup, a limiter or present-mode
// change, or a delayed Xenoblade 2 follow-up. fresh_presents counts the non-repeat present calls whose queue
// submission succeeded; pre.submitted reports submit success, not vkQueuePresentKHR or display success. fresh_fps
// is the wall-time cadence between the first and last counted submission, not the display refresh rate, physical
// display rate or the game's logic rate.
struct FrameRateSample {
    FrameRateSampleTrigger trigger = FrameRateSampleTrigger::Startup;
    double limiter_target = 0;
    double limiter_game = 0;
    double limiter_effective = 0;
    std::string present_mode_actual;
    std::string present_mode_requested;
    uint32_t fresh_presents = 0; // counted non-repeat present calls whose queue submission succeeded
    uint64_t elapsed_ns = 0;
    PresentIntervalReport interval;
    bool movie_is_movie_playing = false; // media::is_movie_playing()
    bool movie_film_active = false;      // media::media_film_active()
};

double fresh_present_fps(uint32_t fresh_presents, uint64_t elapsed_ns);
std::string format_frame_rate_sample(const FrameRateSample& r);

struct LimiterUi {
    double target = 0;
    double game = 0;
    double effective = 0;
};

// One line for the overlay Diagnostics window: target, game rate and effective limit as separate values.
std::string format_limiter_diagnostics(const LimiterUi& s);
// A compact value for a HUD row: "59.97 FPS" at two decimals, "Unlimited" at zero or below.
std::string format_limiter_hud_value(double fps, int decimals = 1);

} // namespace nxrt::gfx
